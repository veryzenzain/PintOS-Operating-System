#include "filesys/inode.h"
#include <list.h>
#include <debug.h>
#include <round.h>
#include <string.h>
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include <stdint.h>

/* CACHE */

#define CACHE_SIZE 64

struct cache_entry {
  bool valid;
  bool dirty;
  bool accessed;
  bool loading;

  block_sector_t sector;
  uint8_t data[BLOCK_SECTOR_SIZE];

  struct lock entry_lock;
  struct condition load_cond;
  struct condition pin_cond;
  int pin_count;
};

static struct cache_entry cache[CACHE_SIZE];
static struct lock cache_lock;
static int clock_hand;
static int64_t cache_accesses;
static int64_t cache_hits;

static struct cache_entry* cache_lookup(block_sector_t sector);
static struct cache_entry* cache_evict(void);
static void cache_pin(struct cache_entry* e);
static void cache_unpin(struct cache_entry* e);
static void cache_read(block_sector_t sector, void* buffer, off_t offset, size_t size);
static void cache_write(block_sector_t sector, const void* buffer, off_t offset, size_t size);
void cache_reset_stats(void);
void cache_get_stats(int64_t* hits, int64_t* accesses);

//initialize buffer cache
void cache_init(void) {
  lock_init(&cache_lock);
  clock_hand = 0;

  for (int i = 0; i < CACHE_SIZE; i++) {
    cache[i].valid = false;
    cache[i].dirty = false;
    cache[i].accessed = false;
    cache[i].loading = false;
    cache[i].sector = (block_sector_t)-1;
    cache[i].pin_count = 0;

    lock_init(&cache[i].entry_lock);
    cond_init(&cache[i].load_cond);
    cond_init(&cache[i].pin_cond);
  }
  cache_accesses = 0;
  cache_hits = 0;
}

//look up sector in the cache
static struct cache_entry* cache_lookup(block_sector_t sector) {
  for (int i = 0; i < CACHE_SIZE; i++) {
    if (cache[i].valid && cache[i].sector == sector) {
      return &cache[i];
    }
  }
  return NULL;
}

void cache_reset_stats(void) {
  lock_acquire(&cache_lock);
  cache_accesses = 0;
  cache_hits = 0;
  lock_release(&cache_lock);
}

void cache_get_stats(int64_t* hits, int64_t* accesses) {
  lock_acquire(&cache_lock);
  if (hits != NULL)
    *hits = cache_hits;
  if (accesses != NULL)
    *accesses = cache_accesses;
  lock_release(&cache_lock);
}

// Inc pin count
static void cache_pin(struct cache_entry* e) { e->pin_count++; }

//dec pin count
static void cache_unpin(struct cache_entry* e) {
  ASSERT(e->pin_count > 0);
  e->pin_count--;
  if (e->pin_count == 0) {
    cond_broadcast(&e->pin_cond, &cache_lock);
  }
}

//choose victim cache entry using clock algorithm; flush if dirty
static struct cache_entry* cache_evict(void) {
  while (true) {
    struct cache_entry* e = &cache[clock_hand];

    //take unused entry
    if (!e->valid) {
      clock_hand = (clock_hand + 1) % CACHE_SIZE;
      return e;
    }
    //evict entry, flush if dirty
    if (e->pin_count == 0) {
      if (!e->accessed) {

        if (e->dirty) {
          cache_pin(e);
          lock_release(&cache_lock);

          lock_acquire(&e->entry_lock);
          block_write(fs_device, e->sector, e->data);
          e->dirty = false;
          lock_release(&e->entry_lock);

          lock_acquire(&cache_lock);
          cache_unpin(e);
        }
        clock_hand = (clock_hand + 1) % CACHE_SIZE;
        return e;
      } else {
        e->accessed = false;
      }
    }
    clock_hand = (clock_hand + 1) % CACHE_SIZE;
  }
}

//read bytes at offset into buffer
static void cache_read(block_sector_t sector, void* buffer, off_t offset, size_t size) {
  ASSERT(size > 0);
  ASSERT(offset >= 0);
  ASSERT(offset + size <= BLOCK_SECTOR_SIZE);

  struct cache_entry* e;

  lock_acquire(&cache_lock);

  cache_accesses++;

  //cache hit
  e = cache_lookup(sector);
  if (e != NULL) {
    cache_hits++;
    cache_pin(e);
    e->accessed = true;
    lock_release(&cache_lock);

    lock_acquire(&e->entry_lock);
    while (e->loading) {
      cond_wait(&e->load_cond, &e->entry_lock);
    }
    memcpy((uint8_t*)buffer, e->data + offset, size);
    lock_release(&e->entry_lock);

    lock_acquire(&cache_lock);
    cache_unpin(e);
    lock_release(&cache_lock);
    return;
  }

  //cache miss
  e = cache_evict();
  e->valid = true;
  e->dirty = false;
  e->accessed = true;
  e->sector = sector;
  e->loading = true;
  cache_pin(e);

  lock_release(&cache_lock);

  lock_acquire(&e->entry_lock);
  block_read(fs_device, sector, e->data);
  e->loading = false;
  cond_broadcast(&e->load_cond, &e->entry_lock);
  memcpy((uint8_t*)buffer, e->data + offset, size);
  lock_release(&e->entry_lock);

  lock_acquire(&cache_lock);
  cache_unpin(e);
  lock_release(&cache_lock);
}

//write bytes from buffer into sector at offset
static void cache_write(block_sector_t sector, const void* buffer, off_t offset, size_t size) {
  ASSERT(size > 0);
  ASSERT(offset >= 0);
  ASSERT(offset + size <= BLOCK_SECTOR_SIZE);

  struct cache_entry* e;

  lock_acquire(&cache_lock);

  cache_accesses++;

  //cache hit
  e = cache_lookup(sector);
  if (e != NULL) {
    cache_hits++;
    cache_pin(e);
    e->accessed = true;
    lock_release(&cache_lock);

    lock_acquire(&e->entry_lock);
    while (e->loading) {
      cond_wait(&e->load_cond, &e->entry_lock);
    }
    memcpy(e->data + offset, buffer, size);
    e->dirty = true;
    lock_release(&e->entry_lock);

    lock_acquire(&cache_lock);
    cache_unpin(e);
    lock_release(&cache_lock);
    return;
  }

  //cache miss
  e = cache_evict();
  e->valid = true;
  e->dirty = false;
  e->accessed = true;
  e->sector = sector;
  e->loading = true;
  cache_pin(e);

  lock_release(&cache_lock);

  lock_acquire(&e->entry_lock);
  //for partial writes we read existing sector contents first
  if (offset != 0 || size != BLOCK_SECTOR_SIZE) {
    block_read(fs_device, sector, e->data);
  }
  memcpy(e->data + offset, buffer, size);
  e->dirty = true;
  e->loading = false;
  cond_broadcast(&e->load_cond, &e->entry_lock);
  lock_release(&e->entry_lock);

  lock_acquire(&cache_lock);
  cache_unpin(e);
  lock_release(&cache_lock);
}

//flushing all dirty cache entries
void cache_flush(void) {
  lock_acquire(&cache_lock);
  for (int i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry* e = &cache[i];
    if (e->valid && e->dirty) {
      while (e->pin_count > 0) {
        cond_wait(&e->pin_cond, &cache_lock);
      }
      cache_pin(e);
      lock_release(&cache_lock);

      lock_acquire(&e->entry_lock);
      block_write(fs_device, e->sector, e->data);
      e->dirty = false;
      lock_release(&e->entry_lock);

      lock_acquire(&cache_lock);
      cache_unpin(e);
    }
  }
  lock_release(&cache_lock);
}

/* INODE */

/* Identifies an inode. */
#define INODE_MAGIC 0x494e4f44
#define FILE_MAX_SECTORS 16384
#define DIRECT_SECTORS 122
#define SINGLE_INDIRECT_SECTORS 128

/* On-disk inode.
   Must be exactly BLOCK_SECTOR_SIZE bytes long. */
struct inode_disk {
  bool isdirectory;
  block_sector_t start; /* First data sector. */
  off_t length;         /* File size in bytes. */
  unsigned magic;       /* Magic number. */
  block_sector_t direct[DIRECT_SECTORS];
  block_sector_t indirect;
  block_sector_t doubly_indirect;
};

/* In-memory inode. */
struct inode {
  struct list_elem elem;  /* Element in inode list. */
  block_sector_t sector;  /* Sector number of disk location. */
  int open_cnt;           /* Number of openers. */
  bool removed;           /* True if deleted, false otherwise. */
  int deny_write_cnt;     /* 0: writes ok, >0: deny writes. */
  struct inode_disk data; /* Inode content. */
  struct lock inode_lock;
};

void inode_lock(struct inode* inode) { lock_acquire(&inode->inode_lock); }

void inode_unlock(struct inode* inode) { lock_release(&inode->inode_lock); }

/* Returns the number of sectors to allocate for an inode SIZE
   bytes long. */
static inline size_t bytes_to_sectors(off_t size) { return DIV_ROUND_UP(size, BLOCK_SECTOR_SIZE); }

static block_sector_t sectorIdx_to_sector(const struct inode_disk* inode_disk,
                                          block_sector_t sector_idx) {
  block_sector_t sector;
  if (sector_idx < DIRECT_SECTORS) {
    sector = inode_disk->direct[sector_idx];
  } else if (sector_idx < DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS) {
    cache_read(inode_disk->indirect, &sector,
               sizeof(block_sector_t) * (sector_idx - DIRECT_SECTORS), sizeof(block_sector_t));
  } else {
    block_sector_t pointer_sector;
    block_sector_t pointer_sector_idx =
        (sector_idx - (DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS)) / SINGLE_INDIRECT_SECTORS;
    block_sector_t data_sector_idx =
        (sector_idx - (DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS)) % SINGLE_INDIRECT_SECTORS;

    cache_read(inode_disk->doubly_indirect, &pointer_sector,
               sizeof(block_sector_t) * pointer_sector_idx, sizeof(block_sector_t));
    cache_read(pointer_sector, &sector, sizeof(block_sector_t) * data_sector_idx,
               sizeof(block_sector_t));
  }

  return sector;
}

/* Returns the block device sector that contains byte offset POS
   within INODE.
   Returns -1 if INODE does not contain data for a byte at offset
   POS. */
static block_sector_t byte_to_sector(const struct inode* inode, off_t pos) {
  ASSERT(inode != NULL);
  if (pos < inode->data.length)
    return sectorIdx_to_sector(&inode->data, pos / BLOCK_SECTOR_SIZE);
  else
    return -1;
}

static size_t allocate_indirect_sectors(block_sector_t sector, int start_idx, int end_idx) {
  for (int i = start_idx; i < end_idx; i++) {
    block_sector_t new_indirect_sector;
    bool success = free_map_allocate(1, &new_indirect_sector);
    if (!success) {
      return i - start_idx;
    }

    cache_write(sector, &new_indirect_sector, sizeof(block_sector_t) * i, sizeof(block_sector_t));
  }
  return end_idx - start_idx;
}

static void release_indirect_sectors(block_sector_t sector, int start_idx, int end_idx) {
  for (int i = start_idx; i < end_idx; i++) {
    block_sector_t allocated_indirect_sector;
    cache_read(sector, &allocated_indirect_sector, sizeof(block_sector_t) * i,
               sizeof(block_sector_t));
    free_map_release(allocated_indirect_sector, 1);
  }
}

static bool inode_extend(struct inode_disk* inode_disk, block_sector_t old_sector,
                         block_sector_t new_sector) {
  bool success = true;
  block_sector_t single_indirect;
  block_sector_t double_indirect;
  block_sector_t direct_and_indirect_sectors = DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS;

  if (old_sector <= DIRECT_SECTORS && new_sector > DIRECT_SECTORS) {
    success = free_map_allocate(1, &single_indirect);
    inode_disk->indirect = single_indirect;
  }

  if (!success) {
    free_map_release(single_indirect, 1);
    return false;
  }

  if (old_sector <= direct_and_indirect_sectors && new_sector > direct_and_indirect_sectors) {
    success = free_map_allocate(1, &double_indirect);
    inode_disk->doubly_indirect = double_indirect;
  }

  if (!success) {
    free_map_release(double_indirect, 1);
    return false;
  }

  if (new_sector > direct_and_indirect_sectors) {
    block_sector_t old_double_indirect_sectors =
        old_sector > direct_and_indirect_sectors ? old_sector - direct_and_indirect_sectors : 0;
    block_sector_t new_double_indirect_sectors = new_sector - direct_and_indirect_sectors;

    block_sector_t start_first_layer_sector =
        DIV_ROUND_UP(old_double_indirect_sectors, SINGLE_INDIRECT_SECTORS);
    block_sector_t last_first_layer_sector =
        DIV_ROUND_UP(new_double_indirect_sectors, SINGLE_INDIRECT_SECTORS);

    size_t allocated_sectors = allocate_indirect_sectors(
        inode_disk->doubly_indirect, start_first_layer_sector, last_first_layer_sector);
    success = (allocated_sectors == last_first_layer_sector - start_first_layer_sector);

    if (!success) {
      release_indirect_sectors(inode_disk->doubly_indirect, start_first_layer_sector,
                               start_first_layer_sector + allocated_sectors);
      return false;
    }
  }

  for (block_sector_t sector = old_sector; sector < new_sector; sector++) {
    block_sector_t new_allocated_sector;
    success = free_map_allocate(1, &new_allocated_sector);
    if (!success) {
      for (block_sector_t i = old_sector; i < sector; i++) {
        block_sector_t allocated_indirect_sector = sectorIdx_to_sector(inode_disk, i);
        free_map_release(allocated_indirect_sector, 1);
      }
      return false;
    }

    if (sector < DIRECT_SECTORS) {
      inode_disk->direct[sector] = new_allocated_sector;
    } else if (sector < DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS) {
      cache_write(inode_disk->indirect, &new_allocated_sector,
                  sizeof(block_sector_t) * (sector - DIRECT_SECTORS), sizeof(block_sector_t));
    } else {
      block_sector_t pointer_sector;
      block_sector_t pointer_sector_idx =
          (sector - direct_and_indirect_sectors) / SINGLE_INDIRECT_SECTORS;
      block_sector_t data_sector_idx =
          (sector - direct_and_indirect_sectors) % SINGLE_INDIRECT_SECTORS;

      cache_read(inode_disk->doubly_indirect, &pointer_sector,
                 sizeof(block_sector_t) * pointer_sector_idx, sizeof(block_sector_t));
      cache_write(pointer_sector, &new_allocated_sector, sizeof(block_sector_t) * data_sector_idx,
                  sizeof(block_sector_t));
    }
  }

  return success;
}

/* List of open inodes, so that opening a single inode twice
   returns the same `struct inode'. */
static struct list open_inodes;
static struct lock open_inodes_lock;

/* Initializes the inode module. */
void inode_init(void) {
  list_init(&open_inodes);
  lock_init(&open_inodes_lock);
}

/* Initializes an inode with LENGTH bytes of data and
   writes the new inode to sector SECTOR on the file system
   device.
   Returns true if successful.
   Returns false if memory or disk allocation fails. */
bool inode_create(block_sector_t sector, off_t length, bool isdirectory) {
  struct inode_disk* disk_inode = NULL;
  bool success = false;

  ASSERT(length >= 0);

  /* If this assertion fails, the inode structure is not exactly
     one sector in size, and you should fix that. */
  ASSERT(sizeof *disk_inode == BLOCK_SECTOR_SIZE);

  disk_inode = calloc(1, sizeof *disk_inode);
  if (disk_inode != NULL) {
    size_t sectors = bytes_to_sectors(length);
    disk_inode->length = length;
    disk_inode->magic = INODE_MAGIC;
    disk_inode->isdirectory = isdirectory;

    success = inode_extend(disk_inode, (block_sector_t)0, (block_sector_t)sectors);
    if (success) {
      cache_write(sector, disk_inode, 0, BLOCK_SECTOR_SIZE);
    }
    free(disk_inode);
  }
  return success;
}

/* Reads an inode from SECTOR
   and returns a `struct inode' that contains it.
   Returns a null pointer if memory allocation fails. */
struct inode* inode_open(block_sector_t sector) {
  struct list_elem* e;
  struct inode* inode;

  lock_acquire(&open_inodes_lock);
  /* Check whether this inode is already open. */
  for (e = list_begin(&open_inodes); e != list_end(&open_inodes); e = list_next(e)) {
    inode = list_entry(e, struct inode, elem);
    if (inode->sector == sector) {
      inode->open_cnt++;
      lock_release(&open_inodes_lock);
      return inode;
    }
  }

  /* Allocate memory. */
  inode = malloc(sizeof *inode);
  if (inode == NULL) {
    lock_release(&open_inodes_lock);
    return NULL;
  }

  /* Initialize. */
  list_push_front(&open_inodes, &inode->elem);
  inode->sector = sector;
  inode->open_cnt = 1;
  inode->deny_write_cnt = 0;
  inode->removed = false;

  lock_init(&inode->inode_lock);

  cache_read(inode->sector, &inode->data, 0, BLOCK_SECTOR_SIZE);
  lock_release(&open_inodes_lock);
  return inode;
}

int iopencnt(const struct inode* inode) { return inode->open_cnt; }

/* Reopens and returns INODE. */
struct inode* inode_reopen(struct inode* inode) {
  if (inode != NULL) {
    lock_acquire(&open_inodes_lock);
    inode->open_cnt++;
    lock_release(&open_inodes_lock);
  }
  return inode;
}

/* Returns INODE's inode number. */
block_sector_t inode_get_inumber(const struct inode* inode) { return inode->sector; }

bool inodeisdir(const struct inode* inode) { return inode->data.isdirectory; }

/* Closes INODE and writes it to disk.
   If this was the last reference to INODE, frees its memory.
   If INODE was also a removed inode, frees its blocks. */
void inode_close(struct inode* inode) {
  /* Ignore null pointer. */
  if (inode == NULL)
    return;

  /* Release resources if this was the last opener. */
  lock_acquire(&open_inodes_lock);
  if (--inode->open_cnt == 0) {
    /* Remove from inode list and release lock. */
    list_remove(&inode->elem);
    lock_release(&open_inodes_lock);

    /* Deallocate blocks if removed. */
    if (inode->removed) {
      /* Release data sectors */
      size_t sectors = bytes_to_sectors(inode_length(inode));
      for (size_t i = 0; i < sectors; i++) {
        free_map_release(sectorIdx_to_sector(&inode->data, i), 1);
      }

      if (sectors > DIRECT_SECTORS) {
        free_map_release(inode->data.indirect, 1);
      }

      if (sectors > DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS) {
        sectors -= DIRECT_SECTORS + SINGLE_INDIRECT_SECTORS;
        block_sector_t pointer_sector;
        block_sector_t pointer_sectors = sectors / SINGLE_INDIRECT_SECTORS;

        for (size_t i = 0; i < pointer_sectors; i++) {
          cache_read(inode->data.doubly_indirect, &pointer_sector, sizeof(block_sector_t) * i,
                     sizeof(block_sector_t));
          free_map_release(pointer_sector, 1);
        }

        free_map_release(inode->data.doubly_indirect, 1);
      }

      free_map_release(inode->sector, 1);
    }

    free(inode);
  } else {
    lock_release(&open_inodes_lock);
  }
}

/* Marks INODE to be deleted when it is closed by the last caller who
   has it open. */
void inode_remove(struct inode* inode) {
  ASSERT(inode != NULL);
  inode->removed = true;
}

/* Reads SIZE bytes from INODE into BUFFER, starting at position OFFSET.
   Returns the number of bytes actually read, which may be less
   than SIZE if an error occurs or end of file is reached. */
off_t inode_read_at(struct inode* inode, void* buffer_, off_t size, off_t offset) {
  uint8_t* buffer = buffer_;
  off_t bytes_read = 0;

  inode_lock(inode);
  cache_read(inode->sector, &inode->data, 0, BLOCK_SECTOR_SIZE);

  off_t new_length = offset + size;
  if (new_length > inode_length(inode)) {
    inode_unlock(inode);
    return 0;
  }

  while (size > 0) {
    /* Disk sector to read, starting byte offset within sector. */
    block_sector_t sector_idx = byte_to_sector(inode, offset);
    int sector_ofs = offset % BLOCK_SECTOR_SIZE;

    /* Bytes left in inode, bytes left in sector, lesser of the two. */
    off_t inode_left = inode_length(inode) - offset;
    int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
    int min_left = inode_left < sector_left ? inode_left : sector_left;

    /* Number of bytes to actually copy out of this sector. */
    int chunk_size = size < min_left ? size : min_left;
    if (chunk_size <= 0)
      break;

    cache_read(sector_idx, buffer + bytes_read, sector_ofs, chunk_size);

    /* Advance. */
    size -= chunk_size;
    offset += chunk_size;
    bytes_read += chunk_size;
  }
  inode_unlock(inode);
  return bytes_read;
}

/* Writes SIZE bytes from BUFFER into INODE, starting at OFFSET.
   Returns the number of bytes actually written, which may be
   less than SIZE if end of file is reached or an error occurs.
   (Normally a write at end of file would extend the inode, but
   growth is not yet implemented.) */
off_t inode_write_at(struct inode* inode, const void* buffer_, off_t size, off_t offset) {
  const uint8_t* buffer = buffer_;
  off_t bytes_written = 0;
  bool extension_success = true;

  inode_lock(inode);
  cache_read(inode->sector, &inode->data, 0, BLOCK_SECTOR_SIZE);

  if (inode->deny_write_cnt) {
    inode_unlock(inode);
    return 0;
  }

  off_t new_length = offset + size;
  size_t new_sector = bytes_to_sectors(new_length);
  if (new_sector > FILE_MAX_SECTORS) {
    inode_unlock(inode);
    return 0;
  }

  off_t old_length = inode_length(inode);
  size_t old_sector = bytes_to_sectors(inode->data.length);
  if (old_sector < new_sector) {
    extension_success = inode_extend(&inode->data, old_sector, new_sector);
  }

  if (!extension_success) {
    inode_unlock(inode);
    return 0;
  }

  if (inode->data.length < new_length) {
    inode->data.length = new_length;
  }
  cache_write(inode->sector, &inode->data, 0, BLOCK_SECTOR_SIZE);

  if (offset > old_length) {
    static char zeros[BLOCK_SECTOR_SIZE];
    off_t gap_size = offset - old_length;
    off_t gap_offset = old_length;

    while (gap_size > 0) {
      block_sector_t sector_idx = byte_to_sector(inode, gap_offset);
      int sector_ofs = gap_offset % BLOCK_SECTOR_SIZE;

      /* Bytes left in inode, bytes left in sector, lesser of the two. */
      off_t inode_left = offset - gap_offset;
      int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
      int min_left = inode_left < sector_left ? inode_left : sector_left;

      /* Number of bytes to actually write into this sector. */
      int chunk_size = gap_size < min_left ? gap_size : min_left;
      if (chunk_size <= 0)
        break;

      cache_write(sector_idx, zeros, sector_ofs, chunk_size);

      /* Advance. */
      gap_size -= chunk_size;
      gap_offset += chunk_size;
    }
  }

  while (size > 0) {
    /* Sector to write, starting byte offset within sector. */
    block_sector_t sector_idx = byte_to_sector(inode, offset);
    int sector_ofs = offset % BLOCK_SECTOR_SIZE;

    /* Bytes left in inode, bytes left in sector, lesser of the two. */
    off_t inode_left = inode_length(inode) - offset;
    int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
    int min_left = inode_left < sector_left ? inode_left : sector_left;

    /* Number of bytes to actually write into this sector. */
    int chunk_size = size < min_left ? size : min_left;
    if (chunk_size <= 0)
      break;

    cache_write(sector_idx, buffer + bytes_written, sector_ofs, chunk_size);

    /* Advance. */
    size -= chunk_size;
    offset += chunk_size;
    bytes_written += chunk_size;
  }
  inode_unlock(inode);
  return bytes_written;
}

/* Disables writes to INODE.
   May be called at most once per inode opener. */
void inode_deny_write(struct inode* inode) {
  inode_lock(inode);

  inode->deny_write_cnt++;
  ASSERT(inode->deny_write_cnt <= inode->open_cnt);

  inode_unlock(inode);
}

/* Re-enables writes to INODE.
   Must be called once by each inode opener who has called
   inode_deny_write() on the inode, before closing the inode. */
void inode_allow_write(struct inode* inode) {
  inode_lock(inode);

  ASSERT(inode->deny_write_cnt > 0);
  ASSERT(inode->deny_write_cnt <= inode->open_cnt);
  inode->deny_write_cnt--;

  inode_unlock(inode);
}

/* Returns the length, in bytes, of INODE's data. */
off_t inode_length(const struct inode* inode) { return inode->data.length; }
