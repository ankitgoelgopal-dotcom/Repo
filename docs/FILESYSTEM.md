# QAR-OS file system

## Layout
```
/            RAM disk (in-memory file system)
/tmp         shared scratch space (RAM): every app with the "storage" capability can read and write it
/data        parent of the per-app private directories
/data/<id>   private directory of the app with that id (created at launch; relative paths start here)
```
Everything outside `/tmp` and the app's own directory is read-only for apps. The `storage` capability (manifest) is required for any
file call; `fs.all` lifts every limit (for system tools such as a file manager). Paths are normalised textually (`.` and `..` are
resolved before the permission check), so `../other-app/x` cannot escape.

## API
POSIX-style calls and `stdio` in the SDK: `open/read/write/close/lseek/ftruncate/fsync/stat/fstat/mkdir/rmdir/unlink/rename`,
`opendir/readdir/closedir`, `fopen/fread/fwrite/fgets/fseek/ftell/...`. Descriptors 0-2 are the console; at most 29 files per process.
Raw syscalls: `SYS_OPEN`.. `SYS_STATFS` in `os_abi.h`. Names up to 255 bytes, paths up to 511.

## Architecture
`kernel/vfs.c` has the mount table, path resolution, permission rules and descriptor tables; a file system is a table of operations
(`struct fs_ops`: lookup, create, read, write, truncate, readdir, unlink, rename, stat, statfs, release). `kernel/ramfs.c` is the
in-memory implementation (file data in page frames, 48 MiB quota, unlinked-but-open files keep their data until closed).
Files are released when a process exits or crashes.

## Status and limits
* Data in the RAM disk is lost at reboot. A **disk file system (FAT32 on an ATA disk, mounted at /data)** is the next step; the VFS
  already supports mounting one.
* No symlinks, no file locking, no permissions per file (the rules above are per directory), no file times other than "modified".
* Reads and writes are limited to 1 MiB per call, and a buffer must lie fully inside the caller's memory.
