#include "filesys/filesys.h"
#include <debug.h>
#include <stdio.h>
#include <string.h>
#include "filesys/file.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "filesys/directory.h"
#include "devices/block.h"
#include <stdint.h>

#include "threads/thread.h"
#include "userprog/process.h"

/*helper function*/
static int get_next_part(char part[NAME_MAX + 1], const char** srcp) {
  const char* src = *srcp;
  char* dst = part;

  /* Skip leading slashes*/
  while (*src == '/') {
    src++;
  }

  if (*src == '\0') {
    return 0;
  }

  while (*src != '/' && *src != '\0') {
    if (dst < part + NAME_MAX) {
      *dst++ = *src;
    } else {
      return -1;
    }
    src++;
  }
  *dst = '\0';

  *srcp = src;

  return 1;
}

static struct dir* getfirstdir(const char* p) {
  struct dir* dir = NULL;

  if (p[0] == '/') {
    dir = dir_open_root();
  } else {
    struct thread* t = thread_current();

    if (t->pcb != NULL && t->pcb->cwd != NULL)
      dir = dir_reopen(t->pcb->cwd);

    else
      dir = dir_open_root();
  }

  return dir;
}

static bool lastcomponent(struct dir* dir, const char part[NAME_MAX + 1], bool wparent,
                          struct dir** dirout, char nout[NAME_MAX + 1]) {
  //we dont need the part to exist
  if (wparent) {
    *dirout = dir;
    strlcpy(nout, part, NAME_MAX + 1);
    return true;
  }

  //whole path
  if (!strcmp(part, ".")) {
    //at target
    *dirout = dir;
    strlcpy(nout, ".", NAME_MAX + 1);

    return true;
  }

  if (!strcmp(part, "..")) {
    //we want the parent dir of dir
    struct inode* pinode = NULL;
    struct dir* parent = NULL;

    if (!dir_lookup(dir, "..", &pinode)) {
      dir_close(dir);

      return false;
    }

    parent = dir_open(pinode);
    if (parent == NULL) {
      inode_close(pinode);
      dir_close(dir);

      return false;
    }

    //parent should be at the parent dir
    dir_close(dir);
    *dirout = parent;

    strlcpy(nout, ".", NAME_MAX + 1);
    return true;
  }
  //part should be in dir
  struct inode* inode = NULL;
  if (!dir_lookup(dir, part, &inode)) {
    dir_close(dir);
    return false;
  }

  inode_close(inode);

  *dirout = dir;
  strlcpy(nout, part, NAME_MAX + 1);
  return true;
}

static bool godowncomponents(struct dir** d, const char part[NAME_MAX + 1]) {
  struct dir* dir = *d;

  if (!strcmp(part, ".")) {
    return true;
  }
  //go to parent dir
  if (!strcmp(part, "..")) {
    struct inode* pinode = NULL;
    struct dir* parent = NULL;

    if (!dir_lookup(dir, "..", &pinode)) {
      dir_close(dir);

      *d = NULL;
      return false;
    }

    parent = dir_open(pinode);
    if (parent == NULL) {

      inode_close(pinode);
      dir_close(dir);

      *d = NULL;
      return false;
    }

    dir_close(dir);

    *d = parent;
    return true;
  }

  struct inode* ninode = NULL;
  if (!dir_lookup(dir, part, &ninode)) {
    dir_close(dir);

    *d = NULL;
    return false;
  }

  if (!inodeisdir(ninode)) {
    inode_close(ninode);
    dir_close(dir);

    *d = NULL;
    return false;
  }

  struct dir* ndir = dir_open(ninode);
  if (ndir == NULL) {
    inode_close(ninode);
    dir_close(dir);

    *d = NULL;
    return false;
  }

  dir_close(dir);
  *d = ndir;
  return true;
}

static bool pathresolver(const char* path, struct dir** dirout, char nout[NAME_MAX + 1],
                         bool wparent) {
  struct dir* dir = NULL;
  const char* src;

  char part[NAME_MAX + 1];
  char next[NAME_MAX + 1];

  int res;

  if (path == NULL || path[0] == '\0') {
    return false;
  }

  dir = getfirstdir(path);
  if (dir == NULL) {
    return false;
  }

  src = path;
  //first part
  res = get_next_part(part, &src);
  if (res == 0) {
    if (wparent) {
      //doesnt exist
      dir_close(dir);
      return false;
    }

    *dirout = dir;
    strlcpy(nout, ".", NAME_MAX + 1);

    return true;

  } else if (res == -1) {
    dir_close(dir);

    return false;
  }

  while (true) {
    const char* svrc = src;
    int nres = get_next_part(next, &svrc);

    bool islast = (nres == 0);

    if (islast) {
      return lastcomponent(dir, part, wparent, dirout, nout);
    }

    //not last go down
    if (!godowncomponents(&dir, part)) {
      return false;
    }

    //we go to next part
    res = get_next_part(part, &src);

    if (res == -1) {
      dir_close(dir);

      return false;
    }
    if (res == 0) {
      dir_close(dir);

      return false;
    }
  }

  dir_close(dir);
  return false;
}

/* Partition that contains the file system. */
struct block* fs_device;

static void do_format(void);

/* Initializes the file system module.
   If FORMAT is true, reformats the file system. */
void filesys_init(bool format) {
  fs_device = block_get_role(BLOCK_FILESYS);
  if (fs_device == NULL)
    PANIC("No file system device found, can't initialize file system.");

  cache_init();
  inode_init();
  free_map_init();

  if (format)
    do_format();

  free_map_open();
}

/* Shuts down the file system module, writing any unwritten data
   to disk. */
void filesys_done(void) {
  cache_flush();
  free_map_close();
}

/* Creates a file named NAME with the given INITIAL_SIZE.
   Returns true if successful, false otherwise.
   Fails if a file named NAME already exists,
   or if internal memory allocation fails. */
bool filesys_create(const char* name, off_t initial_size) {
  block_sector_t inode_sector = 0;
  struct dir* dir = NULL;

  char fname[NAME_MAX + 1];
  if (!pathresolver(name, &dir, fname, true)) {
    return false;
  }

  if (fname[0] == '\0' || !strcmp(fname, ".") || !strcmp(fname, "..")) {
    dir_close(dir);

    return false;
  }

  bool success =
      (dir != NULL && free_map_allocate(1, &inode_sector) &&
       inode_create(inode_sector, initial_size, false) && dir_add(dir, fname, inode_sector));
  if (!success && inode_sector != 0)
    free_map_release(inode_sector, 1);

  dir_close(dir);

  return success;
}

bool filesysmkdir(const char* name) {
  struct dir* parent = NULL;
  char last[NAME_MAX + 1];
  block_sector_t nsector;
  bool ok = false;

  if (!pathresolver(name, &parent, last, true)) {
    return false;
  }

  if (last[0] == '\0' || !strcmp(last, ".") || !strcmp(last, "..")) {
    dir_close(parent);
    return false;
  }

  if (!free_map_allocate(1, &nsector)) {
    dir_close(parent);
    return false;
  }

  struct inode* pinode = dir_get_inode(parent);
  block_sector_t psector = inode_get_inumber(pinode);

  ok = dir_create(nsector, 16, psector);
  if (!ok) {
    free_map_release(nsector, 1);

    dir_close(parent);
    return false;
  }

  ok = dir_add(parent, last, nsector);

  if (!ok) {
    struct inode* ino = inode_open(nsector);

    if (ino != NULL) {
      inode_remove(ino);
      inode_close(ino);
    }
  }

  dir_close(parent);
  return ok;
}

bool filesyschdir(const char* path) {
  struct dir* dir = NULL;
  struct inode* inode = NULL;
  char name[NAME_MAX + 1];
  //fianl inode
  if (!pathresolver(path, &dir, name, false)) {
    return false;
  }

  if (name[0] != '\0' && strcmp(name, ".") != 0) {
    if (!dir_lookup(dir, name, &inode)) {
      dir_close(dir);

      return false;
    }
    dir_close(dir);

  } else {
    inode = dir_get_inode(dir);
    inode_reopen(inode);

    dir_close(dir);
  }

  if (!inodeisdir(inode)) {
    inode_close(inode);
    return false;
  }

  struct dir* newcwd = dir_open(inode);
  if (newcwd == NULL) {
    inode_close(inode);

    return false;
  }

  struct process* pcb = thread_current()->pcb;

  if (pcb == NULL) {
    dir_close(newcwd);
    return false;
  }

  if (pcb->cwd != NULL) {
    dir_close(pcb->cwd);
  }

  pcb->cwd = newcwd;
  return true;
}

/* Opens the file with the given NAME.
   Returns the new file if successful or a null pointer
   otherwise.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
struct file* filesys_open(const char* name) {
  struct dir* dir = NULL;
  struct inode* inode = NULL;

  char fname[NAME_MAX + 1];

  if (!pathresolver(name, &dir, fname, false)) {
    return NULL;
  }

  if (fname[0] == '\0' || !strcmp(fname, ".")) {
    inode = dir_get_inode(dir);
    inode_reopen(inode);

    dir_close(dir);
  } else {
    if (!dir_lookup(dir, fname, &inode)) {
      dir_close(dir);

      return NULL;
    }
    dir_close(dir);
  }

  return file_open(inode);
}

/* Deletes the file named NAME.
   Returns true if successful, false on failure.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
bool filesys_remove(const char* name) {
  struct dir* dir = NULL;
  char fname[NAME_MAX + 1];
  bool suc = false;

  if (!pathresolver(name, &dir, fname, true)) {
    return false;
  }

  if (fname[0] == '\0' || !strcmp(fname, ".") || !strcmp(fname, "..")) {
    dir_close(dir);
    return false;
  }

  struct inode* i = NULL;

  if (!dir_lookup(dir, fname, &i)) {
    dir_close(dir);
    return false;
  }

  struct process* pcb = thread_current()->pcb;
  if (pcb != NULL && pcb->cwd != NULL) {
    struct inode* cwd_inode = dir_get_inode(pcb->cwd);

    if (cwd_inode == i) {
      inode_close(i);
      dir_close(dir);

      return false;
    }
  }

  if (inode_get_inumber(i) == ROOT_DIR_SECTOR) {
    inode_close(i);
    dir_close(dir);
    return false;
  }

  if (inodeisdir(i)) {
    if (iopencnt(i) > 1) {
      inode_close(i);
      dir_close(dir);

      return false;
    }

    struct dir* target_dir = dir_open(i);

    if (target_dir == NULL) {
      inode_close(i);
      dir_close(dir);

      return false;
    }

    if (!dirempty(target_dir)) {
      dir_close(target_dir);
      inode_close(i);
      dir_close(dir);

      return false;
    }

    dir_close(target_dir);
  }

  suc = dir_remove(dir, fname);
  inode_close(i);
  dir_close(dir);

  return suc;
}

/* Formats the file system. */
static void do_format(void) {
  printf("Formatting file system...");
  free_map_create();
  if (!dir_create(ROOT_DIR_SECTOR, 16, ROOT_DIR_SECTOR))
    PANIC("root directory creation failed");
  free_map_close();
  printf("done.\n");
}

void fs_block_reset_stats(void) { block_reset_cnt(fs_device); }

void fs_block_get_stats(int64_t* read_cnt, int64_t* write_cnt) {
  if (read_cnt != NULL)
    *read_cnt = (int64_t)block_read_cnt(fs_device);
  if (write_cnt != NULL)
    *write_cnt = (int64_t)block_write_cnt(fs_device);
}