# QAR-OS file system

## Layout
```
/            RAM disk (in-memory file system)
/tmp         shared scratch space (RAM): every app with the "storage" capability can read and write it
/data        FAT32 on the first ATA disk when there is one (survives reboots), otherwise a RAM directory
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

## Disk: ATA + FAT32 (`kernel/ata.c`, `kernel/fat32.c`)
* **ATA PIO driver:** primary channel, master drive, 28-bit LBA (up to 128 GiB), polling, no interrupts, no DMA. IDENTIFY at boot;
  CD-ROMs (ATAPI) and SATA-signature devices are ignored. Every command waits with a bounded loop, so a dead disk cannot hang the kernel.
* **FAT32 driver** (`struct fs_ops`, mounted at `/data` in `kmain` right after the "GDT/TSS/IDT loaded" line, before apps start):
  whole-disk ("superfloppy") images and the first FAT32 partition (type 0x0B/0x0C) of an MBR disk; 512-byte sectors; any cluster size.
  FAT12/FAT16 are refused (the disk is then ignored and `/data` stays in RAM).
* **Long file names** (UTF-16 on disk, UTF-8 in the API, surrogate pairs included), 8.3 names with the NT lower-case flags,
  numeric-tail short names (`SEEDED~1.TXT`); a long file can also be opened by its short alias.
* **Case-insensitive lookup**, case preserving. Folding covers ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic (not the full Unicode table).
  Names with `\ / : * ? " < > |`, control characters, a trailing dot or space, or invalid UTF-8 are rejected with `EINVAL`.
* **Write-through:** when a call returns, its data, directory entries, both FAT copies and the FSInfo sector are on the disk and the drive
  cache has been flushed. `fsck.fat -n` finds no errors after the test run. Files up to 4 GiB - 1 (`EFBIG` beyond); a write that hits
  a full disk writes what fits, then returns `ENOSPC`. New file space is zero-filled only where it becomes visible (holes, `ftruncate` growth).
* An unlinked file that is still open keeps its clusters until the last handle closes (as on the RAM disk).
* **Limits:** timestamps are stored as UTC (FAT has no time zone); 2-second resolution; no "last access" updates; the dirty flag of the
  volume is not set; a short-name-only entry with bytes above 0x7F is shown as Latin-1; names whose UTF-8 form exceeds 255 bytes
  (made by other systems) are hidden; directories are limited to 65536 entries; one drive only; no hot plug.
* Tested by `scripts/test_disk.sh` (also run by `scripts/test_qemu.sh` and CI): see below.

### Disk test
`truncate -s 64M disk.img; mkfs.fat -F 32 -s 1 disk.img`, files seeded on the host with `mmd`/`mcopy` into `::/org.qar.fstest/`
(`SHORT.TXT` and `Seeded Long File Name.txt`, content `seeded from the host`), then QEMU with
`-boot d -cdrom qaros.iso -drive file=disk.img,format=raw,if=ide,index=0`. `fstest` must pass on FAT (the same battery as on the RAM disk
plus seeded files, case-insensitive names, spaces/dots/Unicode names, case-only renames, a 120-entry directory and free-space accounting);
`fsck.fat -n` must exit 0 afterwards; a second boot must read `persist.txt` = `written-by-fstest`, and `mtype` on the host must read it too.

## Status and limits
* `/tmp` and (without a disk) `/data` are RAM: lost at reboot. With a FAT32 disk attached, `/data` survives reboots.
* No symlinks, no file locking, no permissions per file (the rules above are per directory), no file times other than "modified".
* Reads and writes are limited to 1 MiB per call, and a buffer must lie fully inside the caller's memory.
* Not done: a block cache with write-back (the driver is write-through on purpose), DMA/AHCI/NVMe, a second disk, partition tables other than MBR.
