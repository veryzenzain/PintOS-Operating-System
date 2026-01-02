#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"

static struct semaphore temporary;
static thread_func start_process NO_RETURN;
static thread_func start_fork_process NO_RETURN;
static thread_func start_pthread NO_RETURN;
static bool load(const char* file_name, void (**eip)(void), void** esp);
static bool fork_pages(struct process* parent, void** esp);
static bool install_page(void* upage, void* kpage, bool writable);
bool setup_thread(void (**eip)(void), void** esp);
void push_args_to_stack(void** esp, int argc, char** argv);
void start_exit(int exit_status);
bool load_fork(char* file_name, struct process* parent, void** esp);

//for fd cleanup at exit
static void close_fds(struct process* p);

/* Initializes user programs in the system by ensuring the main
   thread has a minimal PCB so that it can execute and wait for
   the first user process. Any additions to the PCB should be also
   initialized here if main needs those members */
void userprog_init(void) {
  struct thread* t = thread_current();
  bool success;

  /* Allocate process control block
     It is imoprtant that this is a call to calloc and not malloc,
     so that t->pcb->pagedir is guaranteed to be NULL (the kernel's
     page directory) when t->pcb is assigned, because a timer interrupt
     can come at any time and activate our pagedir */
  t->pcb = calloc(sizeof(struct process), 1);
  success = t->pcb != NULL;

  /* Kill the kernel if we did not succeed */
  ASSERT(success);
  list_init(&t->pcb->children);
  list_init(&t->pcb->fd_list);
  list_init(&t->pcb->mapped_pages);
}

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   process id, or TID_ERROR if the thread cannot be created. */
pid_t process_execute(const char* file_name) {
  tid_t tid;
  char* fn_copy;

  sema_init(&temporary, 0);
  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page(0);
  if (fn_copy == NULL)
    return TID_ERROR;
  strlcpy(fn_copy, file_name, PGSIZE);

  // Make a second temporary copy only to extract the thread name.
  // We need this because strtok_r would modify the input string.
  char* name_copy = malloc(strlen(fn_copy) + 1);
  if (!name_copy) {
    palloc_free_page(fn_copy);
    return TID_ERROR;
  }
  strlcpy(name_copy, fn_copy, strlen(fn_copy) + 1);

  // Parse the input string to get the correct file name
  char* save_ptr;
  char* name = strtok_r(name_copy, " ", &save_ptr);

  /* Create a new thread to execute FILE_NAME. */
  struct init_info* new_process_info = malloc(sizeof(struct init_info));
  new_process_info->cmd_line = fn_copy;
  new_process_info->load_success = false;
  new_process_info->parent = thread_current()->pcb;
  sema_init(&new_process_info->load_sema, 0);

  tid = _execute(name, start_process, new_process_info);
  if (tid == TID_ERROR) {
    palloc_free_page(fn_copy);
    return -1;
  }

  return tid;
}

pid_t process_fork_execute(struct intr_frame* parent_if_) {
  tid_t tid;

  struct init_info* new_process_info = malloc(sizeof(struct init_info));
  new_process_info->cmd_line = NULL;
  new_process_info->load_success = false;
  new_process_info->parent = thread_current()->pcb;
  new_process_info->parent_f = parent_if_;
  sema_init(&new_process_info->load_sema, 0);

  char* name_copy = malloc(strlen(thread_current()->pcb->process_name) + 1);
  if (!name_copy) {
    return TID_ERROR;
  }
  strlcpy(name_copy, thread_current()->pcb->process_name,
          strlen(thread_current()->pcb->process_name) + 1);

  tid = _execute(name_copy, start_fork_process, new_process_info);
  if (tid == TID_ERROR) {
    return -1;
  }

  return tid;
}

pid_t _execute(char* file_name, void* start_process, struct init_info* process_info) {
  tid_t tid = thread_create(file_name, PRI_DEFAULT, start_process, process_info);
  free(file_name);
  if (tid == TID_ERROR) {
    return -1;
  }

  sema_down(&process_info->load_sema);
  if (!process_info->load_success) {
    return -1;
  }

  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void start_process(void* process_info_) {
  struct init_info* process_info = (struct init_info*)process_info_;
  char* cmd_line = process_info->cmd_line;
  struct thread* t = thread_current();
  struct intr_frame if_;
  bool success, pcb_success, update_parent_info_success;

  // Extract program name, count Argc, and store argv
  int argc = 0;
  int max_argc = 64;
  char* argv[max_argc];
  char* save_ptr;
  char* token;

  /* Allocate process control block */
  struct process* new_pcb = malloc(sizeof(struct process));
  success = pcb_success = new_pcb != NULL;

  /* Initialize process control block */
  if (success) {
    // Ensure that timer_interrupt() -> schedule() -> process_activate()
    // does not try to activate our uninitialized pagedir
    new_pcb->pagedir = NULL;
    t->pcb = new_pcb;

    // Continue initializing the PCB as normal
    t->pcb->main_thread = t;
    strlcpy(t->pcb->process_name, t->name, sizeof t->name);

    list_init(&t->pcb->children);
    list_init(&t->pcb->fd_list);
    list_init(&t->pcb->mapped_pages);
    t->pcb->next_fd = 2;

    //initialize cwd
    struct process* parentpcb = process_info->parent;
    if (parentpcb != NULL && parentpcb->cwd != NULL) {
      t->pcb->cwd = dir_reopen(parentpcb->cwd);
    } else {
      t->pcb->cwd = dir_open_root();
    }
  }

  /* Allocate argv*/
  if (success) {
    for (token = strtok_r(cmd_line, " ", &save_ptr); token != NULL && argc < max_argc - 1;
         token = strtok_r(NULL, " ", &save_ptr)) {

      argv[argc] = malloc(strlen(token) + 1);
      strlcpy(argv[argc], token, strlen(token) + 1);

      argc++;
    }

    argv[argc] = NULL;
  }

  /* Initialize update_parent_info */
  struct child_info* update_parent_info = malloc(sizeof(struct child_info));
  update_parent_info_success = update_parent_info != NULL;
  success = update_parent_info && success;

  if (success) {
    update_parent_info->pid = t->tid;
    sema_init(&update_parent_info->wait_sema, 0);
    lock_init(&update_parent_info->ref_cnt_lock);
    update_parent_info->ref_cnt = 2;
    list_push_back(&(process_info->parent->children), &(update_parent_info->elem));
    t->pcb->update_parent_info = update_parent_info;
  }

  /* Initialize interrupt frame and load executable. */
  if (success) {
    memset(&if_, 0, sizeof if_);
    if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
    if_.cs = SEL_UCSEG;
    if_.eflags = FLAG_IF | FLAG_MBS;
    success = load(argv[0], &if_.eip, &if_.esp);
  }

  process_info->load_success = success;
  sema_up(&process_info->load_sema);

  if (!success) {
    thread_exit();
  }

  if (!success && pcb_success) {
    /* Handle failure with succesful PCB malloc. Must free the PCB */

    // Avoid race where PCB is freed before t->pcb is set to NULL
    // If this happens, then an unfortuantely timed timer interrupt
    // can try to activate the pagedir, but it is now freed memory
    struct process* pcb_to_free = t->pcb;
    t->pcb = NULL;
    free(pcb_to_free);
  }

  if (!success && update_parent_info_success) {
    list_remove(&update_parent_info->elem);
    free(update_parent_info);
  }

  if (success) {
    push_args_to_stack(&if_.esp, argc, argv);
  }

  /* Clean up. Exit on failure or jump to userspace */
  palloc_free_page(cmd_line);
  // free(process_info_);

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(&if_) : "memory");
  NOT_REACHED();
}

static void start_fork_process(void* process_info_) {
  struct init_info* process_info = (struct init_info*)process_info_;
  struct process* parent = process_info->parent;
  struct thread* t = thread_current();
  struct intr_frame if_;
  bool success, pcb_success, update_parent_info_success;

  /* Allocate process control block */
  struct process* new_pcb = malloc(sizeof(struct process));
  success = pcb_success = new_pcb != NULL;

  /* Initialize process control block */
  if (success) {
    // Ensure that timer_interrupt() -> schedule() -> process_activate()
    // does not try to activate our uninitialized pagedir
    new_pcb->pagedir = NULL;
    t->pcb = new_pcb;

    // Continue initializing the PCB as normal
    t->pcb->main_thread = t;
    strlcpy(t->pcb->process_name, t->name, sizeof t->name);

    list_init(&t->pcb->children);
    list_init(&t->pcb->fd_list);
    list_init(&t->pcb->mapped_pages);

    if (parent != NULL && parent->cwd != NULL) {
      t->pcb->cwd = dir_reopen(parent->cwd);
    } else {
      t->pcb->cwd = dir_open_root();
    }
  }

  /* Copy file descriptors */
  if (success) {
    t->pcb->next_fd = parent->next_fd;

    for (struct list_elem* e = list_begin(&parent->fd_list); e != list_end(&parent->fd_list);
         e = list_next(e)) {

      struct fd_entry* parent_fd = list_entry(e, struct fd_entry, elem);
      struct fd_entry* child_fd = malloc(sizeof(struct fd_entry));
      if (child_fd == NULL) {
        success = false;
        break;
      }

      child_fd->fd = parent_fd->fd;
      child_fd->f = parent_fd->f;

      if (parent_fd->isdirectory) {

        child_fd->dir = dir_reopen(parent_fd->dir);
        child_fd->f = NULL;

      } else {
        child_fd->f = parent_fd->f;
        child_fd->dir = NULL;

        if (child_fd->f != NULL) {
          increase_ref_cnt(child_fd->f);
        }
      }

      list_push_back(&t->pcb->fd_list, &child_fd->elem);
    }
  }

  /* Initialize update_parent_info */
  struct child_info* update_parent_info = malloc(sizeof(struct child_info));
  update_parent_info_success = update_parent_info != NULL;
  success = update_parent_info && success;

  if (success) {
    update_parent_info->pid = t->tid;
    sema_init(&update_parent_info->wait_sema, 0);
    lock_init(&update_parent_info->ref_cnt_lock);
    update_parent_info->ref_cnt = 2;
    list_push_back(&(process_info->parent->children), &(update_parent_info->elem));
    t->pcb->update_parent_info = update_parent_info;
  }

  /* Initialize interrupt frame and load executable. */
  if (success) {
    memset(&if_, 0, sizeof if_);
    success = load_fork(t->pcb->process_name, parent, &if_.esp) && success;
  }

  process_info->load_success = success;
  sema_up(&process_info->load_sema);

  if (!success) {
    thread_exit();
  }

  if (!success && pcb_success) {
    /* Handle failure with succesful PCB malloc. Must free the PCB */

    // Avoid race where PCB is freed before t->pcb is set to NULL
    // If this happens, then an unfortuantely timed timer interrupt
    // can try to activate the pagedir, but it is now freed memory
    struct process* pcb_to_free = t->pcb;
    t->pcb = NULL;
    free(pcb_to_free);
  }

  if (!success && update_parent_info_success) {
    list_remove(&update_parent_info->elem);
    free(update_parent_info);
  }

  if (success) {
    memcpy(&if_, process_info->parent_f, sizeof(struct intr_frame));
  }

  if_.eax = 0;

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(&if_) : "memory");
  NOT_REACHED();
}

/* Waits for process with PID child_pid to die and returns its exit status.
   If it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If child_pid is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given PID, returns -1
   immediately, without waiting.

   This function will be implemented in problem 2-2.  For now, it
   does nothing. */
int process_wait(pid_t child_pid UNUSED) {
  struct thread* cur = thread_current();

  if (cur->pcb == NULL) {
    thread_exit();
    NOT_REACHED();
  }

  struct list* children = &cur->pcb->children;
  struct list_elem* cur_child_e = list_begin(children);
  struct child_info* child_info;

  for (; cur_child_e != list_end(children); cur_child_e = list_next(cur_child_e)) {

    child_info = list_entry(cur_child_e, struct child_info, elem);

    if (child_info->pid == child_pid) {
      sema_down(&child_info->wait_sema);

      list_remove(cur_child_e);
      int exit_status = child_info->exit_status;

      bool single_ref = false;
      lock_acquire(&child_info->ref_cnt_lock);
      child_info->ref_cnt--;

      if (child_info->ref_cnt == 0) {
        single_ref = true;
      }
      lock_release(&child_info->ref_cnt_lock);
      if (single_ref) {
        free(child_info);
      }
      return exit_status;
    }
  }

  return -1;
}

/* Free the current process's resources. */
void process_exit(void) {
  struct thread* cur = thread_current();
  uint32_t* pd;

  if (cur->pcb == NULL) {
    thread_exit();
    NOT_REACHED();
  }

  /* Destroy the current process's page directory and switch back
     to the kernel-only page directory. */
  pd = cur->pcb->pagedir;
  if (pd != NULL) {
    /* Correct ordering here is crucial.  We must set
         cur->pcb->pagedir to NULL before switching page directories,
         so that a timer interrupt can't switch back to the
         process page directory.  We must activate the base page
         directory before destroying the process's page
         directory, or our active page directory will be one
         that's been freed (and cleared). */
    cur->pcb->pagedir = NULL;
    pagedir_activate(NULL);
    pagedir_destroy(pd);
  }

  //allow writes again & close running executable
  if (cur->pcb->exec_file != NULL) {
    file_allow_write(cur->pcb->exec_file);
    file_close(cur->pcb->exec_file);
    cur->pcb->exec_file = NULL;
  }
  if (cur->pcb != NULL && cur->pcb->cwd != NULL) {
    dir_close(cur->pcb->cwd);
    cur->pcb->cwd = NULL;
  }
  //close any open fds of this process
  close_fds(cur->pcb);

  /*Check ref_cnt and release child_info current process is the last referencing it*/
  struct child_info* update_parent_info = cur->pcb->update_parent_info;
  if (update_parent_info != NULL) {

    sema_up(&update_parent_info->wait_sema);

    bool single_ref = false;
    lock_acquire(&update_parent_info->ref_cnt_lock);
    update_parent_info->ref_cnt--;
    if (update_parent_info->ref_cnt == 0) {
      single_ref = true;
    }
    lock_release(&update_parent_info->ref_cnt_lock);

    if (single_ref) {
      free(update_parent_info);
    }
  }

  struct list* children = &cur->pcb->children;
  while (!list_empty(children)) {
    struct list_elem* child = list_pop_front(children);
    struct child_info* child_info = list_entry(child, struct child_info, elem);

    bool single_ref = false;
    lock_acquire(&child_info->ref_cnt_lock);
    child_info->ref_cnt--;
    if (child_info->ref_cnt == 0) {
      single_ref = true;
    }
    lock_release(&child_info->ref_cnt_lock);

    if (single_ref) {
      free(child_info);
    }
  }

  /* Free the PCB of this process and kill this thread
     Avoid race where PCB is freed before t->pcb is set to NULL
     If this happens, then an unfortuantely timed timer interrupt
     can try to activate the pagedir, but it is now freed memory */
  struct process* pcb_to_free = cur->pcb;
  cur->pcb = NULL;
  free(pcb_to_free);

  thread_exit();
}

void start_exit(int exit_status) {
  struct thread* cur = thread_current();
  /* If this thread does not have a PCB, don't worry */
  if (cur->pcb == NULL) {
    thread_exit();
    NOT_REACHED();
  }

  printf("%s: exit(%d)\n", cur->pcb->process_name, exit_status);
  cur->pcb->update_parent_info->exit_status = exit_status;

  process_exit();
}

/* Sets up the CPU for running user code in the current
   thread. This function is called on every context switch. */
void process_activate(void) {
  struct thread* t = thread_current();

  /* Activate thread's page tables. */
  if (t->pcb != NULL && t->pcb->pagedir != NULL)
    pagedir_activate(t->pcb->pagedir);
  else
    pagedir_activate(NULL);

  /* Set thread's kernel stack for use in processing interrupts.
     This does nothing if this is not a user process. */
  tss_update();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32 /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32 /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32 /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16 /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr {
  unsigned char e_ident[16];
  Elf32_Half e_type;
  Elf32_Half e_machine;
  Elf32_Word e_version;
  Elf32_Addr e_entry;
  Elf32_Off e_phoff;
  Elf32_Off e_shoff;
  Elf32_Word e_flags;
  Elf32_Half e_ehsize;
  Elf32_Half e_phentsize;
  Elf32_Half e_phnum;
  Elf32_Half e_shentsize;
  Elf32_Half e_shnum;
  Elf32_Half e_shstrndx;
};

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr {
  Elf32_Word p_type;
  Elf32_Off p_offset;
  Elf32_Addr p_vaddr;
  Elf32_Addr p_paddr;
  Elf32_Word p_filesz;
  Elf32_Word p_memsz;
  Elf32_Word p_flags;
  Elf32_Word p_align;
};

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL 0           /* Ignore. */
#define PT_LOAD 1           /* Loadable segment. */
#define PT_DYNAMIC 2        /* Dynamic linking info. */
#define PT_INTERP 3         /* Name of dynamic loader. */
#define PT_NOTE 4           /* Auxiliary info. */
#define PT_SHLIB 5          /* Reserved. */
#define PT_PHDR 6           /* Program header table. */
#define PT_STACK 0x6474e551 /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1 /* Executable. */
#define PF_W 2 /* Writable. */
#define PF_R 4 /* Readable. */

static bool setup_stack(void** esp);
static bool validate_segment(const struct Elf32_Phdr*, struct file*);
static bool load_segment(struct file* file, off_t ofs, uint8_t* upage, uint32_t read_bytes,
                         uint32_t zero_bytes, bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool load(const char* file_name, void (**eip)(void), void** esp) {
  struct thread* t = thread_current();
  struct Elf32_Ehdr ehdr;
  struct file* file = NULL;
  off_t file_ofs;
  bool success = false;
  int i;

  /* Allocate and activate page directory. */
  t->pcb->pagedir = pagedir_create();
  if (t->pcb->pagedir == NULL)
    goto done;
  process_activate();

  /* Open executable file. */
  file = filesys_open(file_name);
  if (file == NULL) {

    printf("load: %s: open failed\n", file_name);
    goto done;
  }

  //keep exec open and deny writes for process life
  t->pcb->exec_file = file;
  file_deny_write(file);

  /* Read and verify executable header. */
  if (file_read(file, &ehdr, sizeof ehdr) != sizeof ehdr ||
      memcmp(ehdr.e_ident, "\177ELF\1\1\1", 7) || ehdr.e_type != 2 || ehdr.e_machine != 3 ||
      ehdr.e_version != 1 || ehdr.e_phentsize != sizeof(struct Elf32_Phdr) || ehdr.e_phnum > 1024) {
    printf("load: %s: error loading executable\n", file_name);
    goto done;
  }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) {
    struct Elf32_Phdr phdr;

    if (file_ofs < 0 || file_ofs > file_length(file))
      goto done;
    file_seek(file, file_ofs);

    if (file_read(file, &phdr, sizeof phdr) != sizeof phdr)
      goto done;
    file_ofs += sizeof phdr;
    switch (phdr.p_type) {
      case PT_NULL:
      case PT_NOTE:
      case PT_PHDR:
      case PT_STACK:
      default:
        /* Ignore this segment. */
        break;
      case PT_DYNAMIC:
      case PT_INTERP:
      case PT_SHLIB:
        goto done;
      case PT_LOAD:
        if (validate_segment(&phdr, file)) {
          bool writable = (phdr.p_flags & PF_W) != 0;
          uint32_t file_page = phdr.p_offset & ~PGMASK;
          uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
          uint32_t page_offset = phdr.p_vaddr & PGMASK;
          uint32_t read_bytes, zero_bytes;
          if (phdr.p_filesz > 0) {
            /* Normal segment.
                     Read initial part from disk and zero the rest. */
            read_bytes = page_offset + phdr.p_filesz;
            zero_bytes = (ROUND_UP(page_offset + phdr.p_memsz, PGSIZE) - read_bytes);
          } else {
            /* Entirely zero.
                     Don't read anything from disk. */
            read_bytes = 0;
            zero_bytes = ROUND_UP(page_offset + phdr.p_memsz, PGSIZE);
          }
          if (!load_segment(file, file_page, (void*)mem_page, read_bytes, zero_bytes, writable))
            goto done;
        } else
          goto done;
        break;
    }
  }

  /* Set up stack. */
  if (!setup_stack(esp))
    goto done;

  /* Start address. */
  *eip = (void (*)(void))ehdr.e_entry;

  success = true;

done:
  //if load failed, remove deny, close the file
  //if load succeeded, keep open in pcb->exec_file
  if (!success) {
    if (file != NULL) {

      file_allow_write(file);
      file_close(file);
      if (t->pcb)
        t->pcb->exec_file = NULL;
    }
  }
  return success;
}

bool load_fork(char* file_name, struct process* parent, void** esp) {
  struct thread* t = thread_current();
  bool success = false;
  struct file* file = NULL;

  /* Allocate and activate page directory. */
  t->pcb->pagedir = pagedir_create();
  if (t->pcb->pagedir == NULL)
    return success;
  process_activate();

  success = fork_pages(parent, esp);

  /* Open executable file. */
  file = file_reopen(parent->exec_file);
  if (file == NULL) {
    printf("load: %s: open failed\n", file_name);
    goto done;
  }

  //keep exec open and deny writes for process life
  t->pcb->exec_file = file;
  file_deny_write(file);

  /* Set up stack. */
  //success = fork_pages(parent, esp);

done:
  if (!success) {
    if (file != NULL) {
      file_allow_write(file);
      file_close(file);
      if (t->pcb)
        t->pcb->exec_file = NULL;
    }
  }

  return success;
}

static bool fork_pages(struct process* parent, void** esp) {
  struct thread* t = thread_current();
  bool success = true;

  struct list* mapped_pages = &parent->mapped_pages;
  struct list_elem* curpe;

  for (curpe = list_begin(mapped_pages); curpe != list_end(mapped_pages);
       curpe = list_next(curpe)) {
    struct mapped_page_uaddr* parent_mapped_page =
        list_entry(curpe, struct mapped_page_uaddr, elem);
    uint32_t* uaddr = parent_mapped_page->uaddr;

    uint8_t* kpage = palloc_get_page(PAL_USER | PAL_ZERO);

    if (kpage == NULL) {
      success = false;
      break;
    }

    if (!install_page(uaddr, kpage, true)) {
      palloc_free_page(kpage);
      success = false;

      break;
    }

    void* parent_page = pagedir_get_page(parent->pagedir, uaddr);
    void* child_page = pagedir_get_page(t->pcb->pagedir, uaddr);

    ASSERT(parent_page != NULL);
    ASSERT(child_page != NULL);

    memcpy(child_page, parent_page, PGSIZE);
  }

  if (!success) {
    pagedir_destroy(t->pcb->pagedir);
    t->pcb->pagedir = NULL;
    return false;
  }

  *esp = PHYS_BASE;
  return true;
}

/* load() helpers. */

// static bool install_page(void* upage, void* kpage, bool writable);

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool validate_segment(const struct Elf32_Phdr* phdr, struct file* file) {
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK))
    return false;

  /* p_offset must point within FILE. */
  if (phdr->p_offset > (Elf32_Off)file_length(file))
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz)
    return false;

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;

  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr((void*)phdr->p_vaddr))
    return false;
  if (!is_user_vaddr((void*)(phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool load_segment(struct file* file, off_t ofs, uint8_t* upage, uint32_t read_bytes,
                         uint32_t zero_bytes, bool writable) {
  ASSERT((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT(pg_ofs(upage) == 0);
  ASSERT(ofs % PGSIZE == 0);

  file_seek(file, ofs);
  while (read_bytes > 0 || zero_bytes > 0) {
    /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
    size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
    size_t page_zero_bytes = PGSIZE - page_read_bytes;

    /* Get a page of memory. */
    uint8_t* kpage = palloc_get_page(PAL_USER);
    if (kpage == NULL)
      return false;

    /* Load this page. */
    if (file_read(file, kpage, page_read_bytes) != (int)page_read_bytes) {
      palloc_free_page(kpage);
      return false;
    }
    memset(kpage + page_read_bytes, 0, page_zero_bytes);

    /* Add the page to the process's address space. */
    if (!install_page(upage, kpage, writable)) {
      palloc_free_page(kpage);
      return false;
    }

    /* Advance. */
    read_bytes -= page_read_bytes;
    zero_bytes -= page_zero_bytes;
    upage += PGSIZE;
  }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool setup_stack(void** esp) {
  uint8_t* kpage;
  bool success = false;

  kpage = palloc_get_page(PAL_USER | PAL_ZERO);
  if (kpage != NULL) {
    success = install_page(((uint8_t*)PHYS_BASE) - PGSIZE, kpage, true);
    if (success)
      *esp = PHYS_BASE;
    else
      palloc_free_page(kpage);
  }
  return success;
}

void push_args_to_stack(void** esp, int argc, char** argv) {
  // 0) arg_address is an array we use to record
  // where in memory we save each argv string,
  // and this is used later so that we know
  // where our argv pointers should be pointing to.
  char** arg_address = malloc(sizeof *arg_address * (argc > 0 ? argc : 1));
  ASSERT(arg_address != NULL);
  // 1) Push strings right-to-left
  for (int i = argc - 1; i >= 0; i--) {
    size_t len = strlen(argv[i]) + 1;
    *esp = (uint8_t*)(*esp) - len;
    memcpy(*esp, argv[i], len);
    arg_address[i] = (char*)(*esp);
  }

  // 2) Plan remaining pushes for 16B alignment;
  // rest is the total remaining bytes we are going to push
  // in later steps.
  uintptr_t addr = (uintptr_t)(*esp);

  size_t rest = sizeof(char*)          // NULL
                + argc * sizeof(char*) // argv[i]
                + sizeof(char**)       // argv
                + sizeof(int)          // argc
                + sizeof(void*);       // fake return

  uintptr_t addr_now = (uintptr_t)(*esp);

  // (addr_now - (rest - 4)) % 16 == 0
  // we need to exclude our fake return, now our tests for align pass

  size_t rest_excl_fake = rest - sizeof(void*);

  size_t pad = (addr_now - rest_excl_fake) & 15;
  if (pad) {
    *esp = (uint8_t*)(*esp) - pad;
    memset(*esp, 0, pad);
  }

  // 3) argv[argc] = NULL, the NULL terminator
  *esp = (uint8_t*)(*esp) - sizeof(char*);
  *(char**)(*esp) = NULL;

  // 4) argv[i] pointers right to left
  for (int i = argc - 1; i >= 0; i--) {
    *esp = (uint8_t*)(*esp) - sizeof(char*);
    *(char**)(*esp) = arg_address[i];
  }

  // 5) push argv (&argv[0]), a pointer to the
  // start of step 4
  char** argv_on_stack = (char**)(*esp);
  *esp = (uint8_t*)(*esp) - sizeof(char**);
  *(char***)(*esp) = argv_on_stack;

  // 6) push argc
  *esp = (uint8_t*)(*esp) - sizeof(int);
  *(int*)(*esp) = argc;

  // 7) fake return address
  *esp = (uint8_t*)(*esp) - sizeof(void*);
  *(void**)(*esp) = NULL;

  free(arg_address);
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool install_page(void* upage, void* kpage, bool writable) {
  struct thread* t = thread_current();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  bool res = pagedir_get_page(t->pcb->pagedir, upage) == NULL &&
             pagedir_set_page(t->pcb->pagedir, upage, kpage, writable);
  if (!res) {
    return res;
  }

  struct mapped_page_uaddr* page = malloc(sizeof(struct mapped_page_uaddr));
  page->uaddr = upage;

  list_push_back(&(t->pcb->mapped_pages), &(page->elem));

  return res;
}

/* Returns true if t is the main thread of the process p */
bool is_main_thread(struct thread* t, struct process* p) { return p->main_thread == t; }

/* Gets the PID of a process */
pid_t get_pid(struct process* p) { return (pid_t)p->main_thread->tid; }

/* Creates a new stack for the thread and sets up its arguments.
   Stores the thread's entry point into *EIP and its initial stack
   pointer into *ESP. Handles all cleanup if unsuccessful. Returns
   true if successful, false otherwise.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. You may find it necessary to change the
   function signature. */
bool setup_thread(void (**eip)(void) UNUSED, void** esp UNUSED) { return false; }

/* Starts a new thread with a new user stack running SF, which takes
   TF and ARG as arguments on its user stack. This new thread may be
   scheduled (and may even exit) before pthread_execute () returns.
   Returns the new thread's TID or TID_ERROR if the thread cannot
   be created properly.

   This function will be implemented in Project 2: Multithreading and
   should be similar to process_execute (). For now, it does nothing.
   */
tid_t pthread_execute(stub_fun sf UNUSED, pthread_fun tf UNUSED, void* arg UNUSED) { return -1; }

/* A thread function that creates a new user thread and starts it
   running. Responsible for adding itself to the list of threads in
   the PCB.

   This function will be implemented in Project 2: Multithreading and
   should be similar to start_process (). For now, it does nothing. */
static void start_pthread(void* exec_ UNUSED) {}

/* Waits for thread with TID to die, if that thread was spawned
   in the same process and has not been waited on yet. Returns TID on
   success and returns TID_ERROR on failure immediately, without
   waiting.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
tid_t pthread_join(tid_t tid UNUSED) { return -1; }

/* Free the current thread's resources. Most resources will
   be freed on thread_exit(), so all we have to do is deallocate the
   thread's userspace stack. Wake any waiters on this thread.

   The main thread should not use this function. See
   pthread_exit_main() below.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
void pthread_exit(void) {}

/* Only to be used when the main thread explicitly calls pthread_exit.
   The main thread should wait on all threads in the process to
   terminate properly, before exiting itself. When it exits itself, it
   must terminate the process in addition to all necessary duties in
   pthread_exit.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
void pthread_exit_main(void) {}

//close open fds for process
static void close_fds(struct process* p) {
  struct list_elem* e = list_begin(&p->fd_list);
  while (e != list_end(&p->fd_list)) {
    struct fd_entry* fde = list_entry(e, struct fd_entry, elem);
    e = list_remove(&fde->elem);

    if (fde->isdirectory) {
      if (fde->dir != NULL) {
        dir_close(fde->dir);
      }
    } else {
      if (fde->f != NULL) {
        file_close(fde->f);
      }
    }

    free(fde);
  }
}