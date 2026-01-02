#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"    //is_user_vaddr(), PHYS_BASE
#include "userprog/pagedir.h" //pagedir_get_page()
#include "lib/string.h"
#include <stdbool.h>
#include <stdint.h>
#include "lib/kernel/console.h" //putbuf()
#include "userprog/process.h"   //process_exit(),
#include "threads/synch.h"      //lock_init(),lock_acquire(),lock_release()
#include "lib/kernel/list.h"    //fd table helpers
#include "threads/malloc.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "devices/input.h" //input_getc()
#include "filesys/inode.h"
#include "devices/shutdown.h"

static void syscall_handler(struct intr_frame*);
static void val_uaddrMem(const void* uaddr, size_t n);
static void copy_in(void* dst, const void* usr, size_t n);
static void copy_out(void* dst, const void* src, size_t n);
static size_t copy_inStr(char* dst, const char* us, size_t max_len);
static inline void* uaddr_at(const struct intr_frame* f, int index);
static uint32_t arg_u32(const struct intr_frame* f, int index);
static void* arg_ptr(const struct intr_frame* f, int index);
static void arg_buffer(const struct intr_frame* f, int idx_buf, int idx_size, void** user_buf,
                       size_t* size);

static struct fd_entry* fd_lookup(int fd);
static int fd_install(struct file* f);
static bool fd_dltentry(int fd);

static int fdinstalltogether(struct file* f, struct dir* d, bool isdir);

//get curr process page directory
static inline void* cur_pagedir(void) { return thread_current()->pcb->pagedir; }

//bad pointer gets treated as crash
static void dlt_badProg(void) { start_exit(-1); }

//init & handler
void syscall_init(void) { intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall"); }

//our dispatcher
static void syscall_handler(struct intr_frame* f) {
  uint32_t sysno = 0;
  copy_in(&sysno, f->esp, sizeof sysno);

  switch (sysno) {

    case SYS_PRACTICE: {
      int i = (int)arg_u32(f, 0);
      f->eax = (uint32_t)(i + 1);
      break;
    }

    case SYS_HALT: {
      shutdown_power_off();
      break;
    }
    case SYS_EXIT: {
      int status = (int)arg_u32(f, 0);
      f->eax = (uint32_t)status;
      start_exit(status);
      break;
    }

    case SYS_EXEC: {
      const char* u = (const char*)arg_ptr(f, 0); //validate the pointer
      char k[256];
      //here we are copying inot the kernel
      //byte by byte ubtilt we get ther determinant, should handle page boudary @anyone can correct here
      //it copyies, inot kernel memory, so there's no race conditons like changing

      if (copy_inStr(k, u, sizeof k) == 0) {
        f->eax = (uint32_t)-1;
        break;
      }

      f->eax = process_execute(k);
      break;
    }

    case SYS_WAIT: {
      //validate pid_t
      int pid = (int)arg_u32(f, 0);
      f->eax = process_wait(pid);
      break;
    }

    case SYS_FORK: {
      // no arg
      f->eax = process_fork_execute(f);
      break;
    }

    case SYS_WRITE: {
      //write(int fd, const void *buffer, unsigned size)
      int fd = (int)arg_u32(f, 0);
      void* ubuf;
      size_t n;
      arg_buffer(f, 1, 2, &ubuf, &n); //validate ubuf range

      if (fd == 1) {
        //write all or in chunks
        const size_t CHUNK = 512;
        size_t off = 0;
        while (off < n) {
          size_t k = n - off;
          if (k > CHUNK) {
            k = CHUNK;
          }
          putbuf((const char*)ubuf + off, k);
          off += k;
        }
        f->eax = (uint32_t)n;
      } else if (fd == 0) {
        // cuz writing to stdin not ok
        f->eax = (uint32_t)-1;
      } else {
        //write to a regular file
        struct fd_entry* fde = fd_lookup(fd);
        if (!fde) {
          f->eax = (uint32_t)-1;
          break;
        }

        if (fde->isdirectory) {
          f->eax = (uint32_t)-1;
          break;
        }

        //so user cant change buffer while we write
        const size_t MAX = 512;
        uint8_t tmp[512];
        size_t left = n, done = 0;
        while (left > 0) {
          size_t chunk = left > MAX ? MAX : left;
          copy_in(tmp, (uint8_t*)ubuf + done, chunk);

          int w = file_write(fde->f, tmp, (off_t)chunk);

          if (w <= 0) {
            break;
          }
          done += (size_t)w;
          left -= (size_t)w;
          if ((size_t)w < chunk) {
            break;
          } //short write
        }
        f->eax = (uint32_t)done;
      }
      break;
    }

    case SYS_READ: {
      //int read (int fd, void *buffer, unsigned size)
      int fd = (int)arg_u32(f, 0);
      void* ubuf;
      size_t n;
      arg_buffer(f, 1, 2, &ubuf, &n); //validate user range

      if (fd == 1) {
        //cuz reading from stdout not ok
        f->eax = (uint32_t)-1;
        break;
      }
      size_t done = 0;

      if (fd == 0) {
        //stdin from input
        while (done < n) {
          uint8_t c = input_getc();
          copy_out((uint8_t*)ubuf + done, &c, 1);
          done++;
        }
        f->eax = (uint32_t)done;
        break;
      }
      // if fd > 1, read from file
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        f->eax = (uint32_t)-1;
        break;
      }

      if (fde->isdirectory) {
        f->eax = (uint32_t)-1;
        break;
      }

      const size_t MAX = 512;
      uint8_t tmp[512];
      size_t left = n;
      done = 0;
      while (left > 0) {
        size_t chunk = left > MAX ? MAX : left;

        int r = file_read(fde->f, tmp, (off_t)chunk);

        if (r <= 0) {
          break;
        }
        copy_out((uint8_t*)ubuf + done, tmp, (size_t)r);
        done += (size_t)r;
        left -= (size_t)r;
        if ((size_t)r < chunk) {
          break;
        } //short read
      }
      f->eax = (uint32_t)done;
      break;
    }

    case SYS_CREATE: {
      //bool create (const char *file, unsigned initial_size) */
      const char* ufile = (const char*)arg_ptr(f, 0);
      unsigned initial = (unsigned)arg_u32(f, 1);

      char namebuf[256];
      size_t n = copy_inStr(namebuf, ufile, sizeof namebuf);
      if (n == 0) {
        f->eax = false;
        break;
      } //reject

      bool ok = filesys_create(namebuf, (off_t)initial);

      f->eax = ok;
      break;
    }

    case SYS_REMOVE: {
      //bool remove (const char *file)
      const char* ufile = (const char*)arg_ptr(f, 0);
      char namebuf[256];
      size_t n = copy_inStr(namebuf, ufile, sizeof namebuf);
      if (n == 0) {
        f->eax = false;
        break;
      }

      bool ok = filesys_remove(namebuf);

      f->eax = ok;
      break;
    }

    case SYS_OPEN: {
      const char* ufile = (const char*)arg_ptr(f, 0);

      char namebuf[256];
      size_t n = copy_inStr(namebuf, ufile, sizeof namebuf);
      if (n == 0) {
        f->eax = (uint32_t)-1;
        break;
      } //reject

      struct file* fp = filesys_open(namebuf);

      if (!fp) {
        f->eax = (uint32_t)-1;
        break;
      }

      struct inode* inode = file_get_inode(fp);
      bool isdir = inodeisdir(inode);

      int newfd;

      if (isdir) {
        struct dir* dir = dir_open(inode_reopen(inode));

        file_close(fp);

        if (dir == NULL) {
          f->eax = (uint32_t)-1;
          break;
        }

        newfd = fdinstalltogether(NULL, dir, true);
      } else {

        newfd = fdinstalltogether(fp, NULL, false);
      }

      if (newfd < 0) {

        if (isdir) {
        } else {
          file_close(fp);
        }

        f->eax = (uint32_t)-1;
      } else {
        f->eax = (uint32_t)newfd;
      }
      break;
    }

    case SYS_CLOSE: {
      //void close (int fd)
      int fd = (int)arg_u32(f, 0);
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        break;
      }

      struct file* fp = fde->f;

      struct dir* dir = fde->dir;
      bool isdir = fde->isdirectory;

      fd_dltentry(fd);

      if (isdir) {
        if (dir != NULL) {
          dir_close(dir);
        }
      } else {
        if (fp != NULL) {
          file_close(fp);
        }
      }
      break;
    }

    case SYS_FILESIZE: {
      //int filesize (int fd)
      int fd = (int)arg_u32(f, 0);
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        f->eax = (uint32_t)-1;
        break;
      }
      if (fde->isdirectory) {
        f->eax = (uint32_t)-1;
        break;
      }

      int len = file_length(fde->f);

      f->eax = (uint32_t)len;
      break;
    }

    case SYS_SEEK: {
      //void seek (int fd, unsigned position)
      int fd = (int)arg_u32(f, 0);
      unsigned pos = (unsigned)arg_u32(f, 1);
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        break;
      }
      if (fde->isdirectory) {
        break;
      }

      file_seek(fde->f, (off_t)pos);

      break;
    }

    case SYS_TELL: {
      //unsigned tell (int fd)
      int fd = (int)arg_u32(f, 0);
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        f->eax = 0;
        break;
      }
      if (fde->isdirectory) {
        f->eax = 0;
        break;
      }

      unsigned pos = (unsigned)file_tell(fde->f);

      f->eax = pos;
      break;
    }

    case SYS_CACHE_RESET: {
      cache_reset_stats();
      fs_block_reset_stats();
      break;
    }

    case SYS_CACHE_STATS: {
      void* hits_u = (void*)arg_u32(f, 0);
      void* accesses_u = (void*)arg_u32(f, 1);
      int64_t hits = 0, accesses = 0;
      cache_get_stats(&hits, &accesses);
      copy_out(hits_u, &hits, sizeof hits);
      copy_out(accesses_u, &accesses, sizeof accesses);
      break;
    }

    case SYS_BLOCK_RESET: {
      fs_block_reset_stats();
      break;
    }

    case SYS_BLOCK_STATS: {
      void* reads_u = (void*)arg_u32(f, 0);
      void* writes_u = (void*)arg_u32(f, 1);
      int64_t reads = 0, writes = 0;
      fs_block_get_stats(&reads, &writes);
      copy_out(reads_u, &reads, sizeof reads);
      copy_out(writes_u, &writes, sizeof writes);
      break;
    }
    case SYS_CHDIR: {
      const char* upath = (const char*)arg_ptr(f, 0);
      char kpath[256];

      if (copy_inStr(kpath, upath, sizeof kpath) == 0) {
        f->eax = false;
        break;
      }

      f->eax = filesyschdir(kpath);
      break;
    }
    case SYS_MKDIR: {
      const char* upath = (const char*)arg_ptr(f, 0);
      char kpath[256];

      if (copy_inStr(kpath, upath, sizeof kpath) == 0) {
        f->eax = false;
        break;
      }

      bool ok = filesysmkdir(kpath);

      f->eax = ok;
      break;
    }
    case SYS_READDIR: {
      int fd = (int)arg_u32(f, 0);
      char* uname = (char*)arg_ptr(f, 1);

      val_uaddrMem(uname, NAME_MAX + 1);

      struct fd_entry* fde = fd_lookup(fd);

      if (!fde || !fde->isdirectory) {
        f->eax = false;
        break;
      }

      char kbuf[NAME_MAX + 1];
      bool ok;

      ok = dir_readdir(fde->dir, kbuf);

      if (!ok) {
        f->eax = false;
        break;
      }

      size_t l = strnlen(kbuf, NAME_MAX);
      copy_out(uname, kbuf, l + 1);

      f->eax = true;
      break;
    }
    case SYS_ISDIR: {
      int fd = (int)arg_u32(f, 0);
      struct fd_entry* fde = fd_lookup(fd);

      if (!fde) {
        f->eax = false;
        break;
      }
      f->eax = fde->isdirectory;

      break;
    }
    case SYS_INUMBER: {
      int fd = (int)arg_u32(f, 0);
      struct fd_entry* fde = fd_lookup(fd);
      if (!fde) {
        f->eax = (uint32_t)-1;
        break;
      }

      struct inode* inode = NULL;
      if (fde->isdirectory) {
        inode = dir_get_inode(fde->dir);
      } else {
        inode = file_get_inode(fde->f);
      }

      if (inode == NULL) {
        f->eax = (uint32_t)-1;
        break;
      }

      f->eax = (uint32_t)inode_get_inumber(inode);
      break;
    }

    default:
      f->eax = (uint32_t)-1;
      break;
  }
}

//validate uadddr memory range
static void val_uaddrMem(const void* uaddr, size_t n) {
  if (uaddr == NULL) {
    dlt_badProg();
  }
  if (!is_user_vaddr(uaddr)) {
    dlt_badProg();
  }

  if (n == 0) {
    return;
  }
  const uint8_t* begin = (const uint8_t*)uaddr;

  //i liked your approach, but maybe be more stricted to physbase
  //so we are in between begin <= end and end <=physbase
  uintptr_t bgn = (uintptr_t)begin;
  uintptr_t lim = (uintptr_t)PHYS_BASE;

  //if n is large , and it goes over the begin + n
  // or exceeds the physbase, we fail
  if (n > lim - bgn) {
    dlt_badProg();
  }

  const uint8_t* end = begin + n;

  if (!is_user_vaddr(end - 1)) {
    dlt_badProg();
  }

  void* pd = cur_pagedir();

  for (uint8_t* p = (uint8_t*)pg_round_down(begin); p < end; p += PGSIZE) {
    if (pagedir_get_page(pd, p) == NULL) {
      dlt_badProg();
    }
  }
}

//validate whole region, good copies
static void copy_in(void* dst, const void* usr, size_t n) {
  val_uaddrMem(usr, n);
  memcpy(dst, usr, n);
}

static void copy_out(void* dst, const void* src, size_t n) {
  val_uaddrMem(dst, n);
  memcpy(dst, src, n);
}

//validate,copy user string
static size_t copy_inStr(char* dst, const char* us, size_t max_len) {
  if (us == NULL) {
    dlt_badProg();
  }
  size_t len = 0;
  void* pd = cur_pagedir();
  const char* p = us;

  while (true) {
    if (!is_user_vaddr(p) || pagedir_get_page(pd, pg_round_down(p)) == NULL) {
      dlt_badProg();
    }
    char c = *p; //ok after mapping check
    if (dst && len + 1 < max_len) {
      dst[len] = c;
    }
    len++;

    if (c == '\0') {
      if (dst && max_len > 0) {
        dst[len - 1] = '\0';
      }
      return len - 1; //not counting null
    }
    p++;
  }
}

//pulling args off the stack

static inline void* uaddr_at(const struct intr_frame* f, int index) {
  const uint8_t* base = (const uint8_t*)f->esp;
  const void* uaddr = base + 4 + 4 * index;
  val_uaddrMem(uaddr, sizeof(uint32_t));
  return (void*)uaddr;
}

static uint32_t arg_u32(const struct intr_frame* f, int index) {
  uint32_t v = 0;
  copy_in(&v, uaddr_at(f, index), sizeof v);
  return v;
}

//fetches a pointer val
static void* arg_ptr(const struct intr_frame* f, int index) {
  uintptr_t p = (uintptr_t)arg_u32(f, index);
  if (p == 0 || !is_user_vaddr((void*)p)) {
    dlt_badProg();
  }
  return (void*)p;
}

//for syscalls with (buf, size)
static void arg_buffer(const struct intr_frame* f, int idx_buf, int idx_size, void** user_buf,
                       size_t* size) {
  void* ub = arg_ptr(f, idx_buf);
  size_t n = (size_t)arg_u32(f, idx_size);
  if (n > 0) {
    val_uaddrMem(ub, n);
  }
  *user_buf = ub;
  *size = n;
}

//FD TABLE HELPERS
static struct fd_entry* fd_lookup(int fd) {
  if (fd < 2) {
    return NULL;
  } //0/1 are stdin/stdout
  struct process* p = thread_current()->pcb;
  for (struct list_elem* e = list_begin(&p->fd_list); e != list_end(&p->fd_list);
       e = list_next(e)) {
    struct fd_entry* fde = list_entry(e, struct fd_entry, elem);
    if (fde->fd == fd) {
      return fde;
    }
  }
  return NULL;
}

static int fd_install(struct file* f) {
  struct process* p = thread_current()->pcb;
  struct fd_entry* fde = malloc(sizeof *fde);
  if (!fde) {
    return -1;
  }
  fde->fd = p->next_fd++;
  fde->f = f;
  list_push_back(&p->fd_list, &fde->elem);
  return fde->fd;
}

static int fdinstalltogether(struct file* f, struct dir* d, bool isdir) {
  struct thread* t = thread_current();
  struct process* p = t->pcb;

  if (p == NULL) {
    return -1;
  }

  struct fd_entry* fde = malloc(sizeof *fde);
  if (fde == NULL) {
    return -1;
  }

  fde->fd = p->next_fd++;
  fde->isdirectory = isdir;

  if (isdir) {
    fde->dir = d;
    fde->f = NULL;
  } else {
    fde->f = f;
    fde->dir = NULL;
  }

  list_push_back(&p->fd_list, &fde->elem);

  return fde->fd;
}

static bool fd_dltentry(int fd) {
  struct fd_entry* fde = fd_lookup(fd);
  if (!fde) {
    return false;
  }
  list_remove(&fde->elem);
  free(fde);
  return true;
}
