#ifndef USERPROG_PROCESS_H
#define USERPROG_PROCESS_H

#include "threads/thread.h"
#include <stdint.h>
#include "lib/kernel/list.h"
#include "filesys/file.h"

#include "filesys/directory.h"

// At most 8MB can be allocated to the stack
// These defines will be used in Project 2: Multithreading
#define MAX_STACK_PAGES (1 << 11)
#define MAX_THREADS 127

/* PIDs and TIDs are the same type. PID should be
   the TID of the main thread of the process */
typedef tid_t pid_t;

/* Thread functions (Project 2: Multithreading) */
typedef void (*pthread_fun)(void*);
typedef void (*stub_fun)(pthread_fun, void*);

//node in fd table
struct fd_entry {
  int fd;
  struct file* f;
  struct list_elem elem;

  struct dir* dir;
  bool isdirectory;
};

/* The process control block for a given process. Since
   there can be multiple threads per process, we need a separate
   PCB from the TCB. All TCBs in a process will have a pointer
   to the PCB, and the PCB will have a pointer to the main thread
   of the process, which is `special`. */
struct process {
  /* Owned by process.c. */
  uint32_t* pagedir;          /* Page directory. */
  char process_name[16];      /* Name of the main thread */
  struct thread* main_thread; /* Pointer to main thread */
  struct list children;
  struct child_info* update_parent_info;
  struct list mapped_pages;

  //fd  table
  struct list fd_list;
  int next_fd;
  struct file* exec_file;

  struct dir* cwd;
};

struct child_info {
  pid_t pid;
  struct semaphore wait_sema;
  int exit_status;
  struct lock ref_cnt_lock;
  int ref_cnt;
  struct list_elem elem;
};

struct init_info {
  struct semaphore load_sema;
  bool load_success;
  struct process* parent;
  char* cmd_line;
  struct intr_frame* parent_f;
};

struct mapped_page_uaddr {
  uint8_t* uaddr;
  struct list_elem elem;
};

void userprog_init(void);

pid_t process_execute(const char* file_name);
int process_wait(pid_t);
void process_exit(void);
void process_activate(void);
void start_exit(int);

bool is_main_thread(struct thread*, struct process*);
pid_t get_pid(struct process*);

tid_t pthread_execute(stub_fun, pthread_fun, void*);
tid_t pthread_join(tid_t);
void pthread_exit(void);
void pthread_exit_main(void);

pid_t process_fork_execute(struct intr_frame* parent_if);

#endif /* userprog/process.h */
