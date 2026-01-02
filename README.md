# PintOS Operating System

This repo showcases low-level systems work in C across a real privilege boundary (user ↔ kernel): memory safety, synchronization, resource lifetime management, and storage performance.


## What’s implemented

### 1) Process and Syscall Layer

**Argument passing**
- Properly constructs the initial user stack so `main(int argc, char** argv)` receives the expected values.

**Process control syscalls**
- `halt`, `exit(status)`
- `exec(cmd_line)` + parent/child synchronization so `exec` reports load success/failure
- `wait(pid)`
- `fork()` (process duplication semantics per spec)

**File operation syscalls**
- `create`, `remove`, `open`, `filesize`
- `read`, `write` (with `stdin`/`stdout` behavior)
- `seek`, `tell`, `close`

**Safe user memory access**
- Validates user pointers and buffers used in syscalls (rejects null, unmapped, or kernel-space addresses).
- On invalid access: terminates only the offending user process (kernel remains stable).

---

### 2) Performance and Storage Features

**Buffer cache (64 blocks)**
- Adds a 64-entry cache of disk blocks to speed up reads and coalesce writes.
- Implements eviction + dirty handling (write-back on eviction / shutdown as required).

**Extensible files**
- Replaces contiguous allocation limitations so files can grow.
- Uses an indexed inode-style design (direct/indirect pointers) to keep random access fast.

**Subdirectories and path resolution**
- Adds support for directories usable by user programs:
  - new directory syscalls: `chdir`, `mkdir`, `readdir`, `isdir`
  - updates existing syscalls to work with directories (e.g., `open`, `remove`, `exec`, `close`, `inumber`)
- Adds relative + absolute path support for any syscall taking a file path.

---

## Design highlights

- **Privilege boundary hardening:** defensive syscall argument parsing + user-memory validation.
- **OS synchronization:** correct coordination between parent/child (`exec`/`wait`) and safe concurrent file system access.
- **Performance engineering:** block-level buffer cache to reduce disk I/O and improve throughput.
- **Real FS semantics:** inode-based file growth, directory entries, and path traversal.

---

## Repo map

- `src/userprog/`
  - `process.c`: process lifecycle (`exec`, `wait`, `fork`), ELF loading, stack setup
  - `syscall.c`: syscall dispatch, validation and syscall implementations
- `src/filesys/`
  - `inode.c`: extensible inode, block mapping and buffer cache
  - `directory.c`: directories and path traversal
  - `free-map.c`: disk sector allocation bookkeeping
