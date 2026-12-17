// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Disk images for the FatFs host tests (made for the exFAT checker's, docs/design/sd-check.md
// §8, §10.4, which went in ext4.md §17's step 3; this file goes in step 5): a sparse RAM disk,
// FatFs's diskio over it (host-compiled ff.c and ffunicode.c see it as drive 0), and
// an image builder that formats with `sd format`'s parameters and fills a tree of files.
//
// The disk keeps a snapshot: fsck_disk_snapshot() marks the current contents, and
// fsck_disk_restore() puts them back by undoing only the sectors written since (an undo journal,
// not a copy), so a test can rewind an image hundreds of times cheaply.
//
// This file defines FatFs's disk_*(), get_fattime(), ff_memalloc() and ff_memfree(): a test
// program links it instead of defining its own.

#ifndef SOS_FSCK_DISK_H
#define SOS_FSCK_DISK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ff.h"

#define FSCK_DISK_ALIGN 8192u   // f_mkfs's align, as `sd format` passes it (CARDFS_ALIGN_SECTORS, fs/fat/cardfs.h)

typedef struct fsck_disk fsck_disk_t;

// A disk of `sectors` 512-byte sectors, all zero. Sectors cost memory only once written with
// something other than zeros.
fsck_disk_t *fsck_disk_new(uint64_t sectors);
void fsck_disk_free(fsck_disk_t *d);
// A full, independent copy (no snapshot).
fsck_disk_t *fsck_disk_copy(const fsck_disk_t *d);
uint64_t fsck_disk_sectors(const fsck_disk_t *d);

// One sector. Out of range: get reads zeros, put does nothing.
void fsck_disk_get(const fsck_disk_t *d, uint64_t lba, uint8_t *buf);
void fsck_disk_put(fsck_disk_t *d, uint64_t lba, const uint8_t *buf);

// fsck_io_t-shaped callbacks (ctx: the fsck_disk_t). False when the range is past the end.
bool fsck_disk_read(void *ctx, uint64_t lba, uint32_t count, uint8_t *buf);
bool fsck_disk_write(void *ctx, uint64_t lba, uint32_t count, const uint8_t *buf);

// Same contents, sector by sector (sizes too).
bool fsck_disk_equal(const fsck_disk_t *a, const fsck_disk_t *b);

// Snapshot: from now on every first write to a sector saves its old contents. restore() puts
// them back and keeps the same snapshot, so it can be called again and again. snapshot() again
// moves the mark to the current contents.
void fsck_disk_snapshot(fsck_disk_t *d);
void fsck_disk_restore(fsck_disk_t *d);
// Sectors whose contents differ from the snapshot's, in the order they were first written:
// up to `max` LBAs into `out`; returns how many differ in all.
size_t fsck_disk_changed(const fsck_disk_t *d, uint64_t *out, size_t max);

// FatFs: drive "0:" is `d` (NULL: no disk). mount() attaches and mounts (false if FatFs won't);
// unmount() unmounts and detaches. fsck_disk_fs() is the FATFS while mounted.
void fsck_disk_attach(fsck_disk_t *d);
// Power cut for FatFs's writes through drive 0: sectors written after the first
// `fsck_disk_cut_after` (counted in fsck_disk_writes, from wherever the caller zeroed it) are
// dropped and reported written. -1: off.
extern int64_t fsck_disk_cut_after;
extern uint32_t fsck_disk_writes;
bool fsck_disk_mount(fsck_disk_t *d);

// CTRL_SYNC answers RES_ERROR while this is set, as the board's glue does when the SD driver's
// sync() fails (src/files/sdcard.c, #494).
extern bool fsck_disk_sync_fails;
// Reads FatFs makes before every read fails (RES_ERROR, #555); -1: no limit (the default).
extern int64_t fsck_disk_reads_left;
// Called after each read FatFs makes, with its first sector, if set (NULL: the default).
extern void (*fsck_disk_on_read)(LBA_t sector);
void fsck_disk_unmount(void);
FATFS *fsck_disk_fs(void);

// The clock FatFs dates what it writes by (get_fattime()): FAT's date << 16 | time, as
// timeconv_to_fat() gives them; 0 (the default): 2026-11-27 00:00.
extern DWORD fsck_disk_fattime;

// Drive "1:", for a test that mounts two volumes at once (#1008; unused since the directory
// tables' tests went, ext4.md §17 step 4; goes with this file in step 5).
// No faults on it: the fault switches above are drive 0's.
bool fsck_disk_mount1(fsck_disk_t *d);
void fsck_disk_unmount1(void);
FATFS *fsck_disk_fs1(void);
// Sectors FatFs has read from drive 0 and drive 1 (a test zeroes them when it likes).
extern uint64_t fsck_disk_sectors_read[2];

// --- the builder ----------------------------------------------------------------------------

// f_mkfs on a new disk with `sd format`'s MKFS_PARM (on_format_confirm() in src/files/sdcard.c:
// align 8192, a partition table, n_fat 1) except where given: `fmt` FM_FAT32 or FM_EXFAT,
// `n_fat` 1 or 2, `au` the cluster size in bytes (0: f_mkfs's choice). NULL if f_mkfs fails.
// The disk is left unmounted.
fsck_disk_t *fsck_disk_format(uint64_t sectors, BYTE fmt, BYTE n_fat, DWORD au);
// The same with f_mkfs's `align` (sectors) given: below 8192, an image smaller than 16 MB has room
// for its data area (small images).
fsck_disk_t *fsck_disk_format_aligned(uint64_t sectors, BYTE fmt, BYTE n_fat, DWORD au,
                                      UINT align);

// A FAT32 image, for the tests of refusing one (SOS uses exFAT cards only): 128 MB, 1 KB
// clusters (about 130000, above FAT32's 65526 minimum), MBR; one FAT, or two as a PC might.
// FSCK_DISK_SMALL_SECTORS is the size most host tests' images take too.
#define FSCK_DISK_SMALL_SECTORS (1u << 18)
fsck_disk_t *fsck_disk_fat32(BYTE n_fat);

// Write a file of `size` bytes whose contents depend on `path` and `salt`
// (fsck_disk_pattern()), creating or replacing it. The disk must be mounted.
bool fsck_disk_put_file(const char *path, uint32_t size, uint32_t salt);
// The byte at `pos` of such a file.
uint8_t fsck_disk_pattern(const char *path, uint32_t salt, uint32_t pos);

// A populated tree on the mounted disk: about 40 files in nested directories, long and
// Unicode names, empty files and directories, files of one cluster and of many, and a
// directory of several clusters. False if FatFs fails.
bool fsck_disk_populate(void);

// Every directory and file of the mounted disk, breadth first, without recursion. For a file,
// `fp` is the file opened for reading (the callback may read it; it's closed afterwards); for a
// directory it is NULL. `path` starts with "/". The callback returns false to stop the walk.
// Returns false if FatFs fails to read a directory or open a file (or the callback stopped).
typedef bool (*fsck_disk_walk_fn)(const char *path, const FILINFO *info, FIL *fp, void *ctx);
bool fsck_disk_walk(fsck_disk_walk_fn fn, void *ctx);

#endif
