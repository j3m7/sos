// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FS_EXT4_SHAPE_H
#define SOS_FS_EXT4_SHAPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The shape check (docs/design/ext4.md §5.5): before lwext4 mounts a volume, SOS reads the
// superblock and the journal's own superblock itself, and refuses a volume that isn't of the
// shape `sd format` makes. It checks what the volume says it is, not who made it, and it is no
// defence by itself: a crafted card can claim any superblock. It keeps the code behind a
// refused feature out of reach, and the volumes lwext4 sees to the one shape the tests cover.
//
// Accepted:
//   incompatible features   exactly filetype and extent; needs-recovery may be set
//   read-only-compatible    nothing beyond sparse_super and large_file
//   compatible              has_journal, and nothing beyond it and dir_index
//   block size              want->block_size
//   inode size              256
//   journal                 inode 8, at most want->journal_blocks long, every block inside
//                           the volume (by an extent tree of depth 0, as Linux's mkfs.ext4
//                           makes it, or by the block map, as lwext4's ext4_mkfs() does), its
//                           superblock agreeing
//   block count             fits want->volume_bytes
//
// The volume is read through `read`: `len` bytes at byte `off` of the volume into `buf`; it
// returns false when it can't. Reads are at most one block and are all inside the first
// want->volume_bytes. Pure: no globals, nothing allocated (about 1 KB of stack with what it calls).

typedef bool (*ext4_shape_read_fn)(void *ctx, uint64_t off, void *buf, size_t len);

typedef struct {
    uint32_t block_size;        // 1024 or 4096: this board's `sd format` (ext4.md §5.6)
    uint32_t journal_blocks;    // the longest journal accepted, in blocks
    uint64_t volume_bytes;      // the partition's size
} ext4_shape_want_t;

typedef enum {
    EXT4_SHAPE_OK,
    EXT4_SHAPE_IO,              // a read failed
    EXT4_SHAPE_NOT_EXT4,        // no ext2/3/4 superblock (magic, revision)
    EXT4_SHAPE_FEATURES,        // a feature flag outside the accepted sets, or one missing
    EXT4_SHAPE_BLOCK_SIZE,
    EXT4_SHAPE_INODE_SIZE,
    EXT4_SHAPE_GEOMETRY,        // block count, groups or the first data block don't fit
    EXT4_SHAPE_JOURNAL,         // the journal isn't as `sd format` makes it
} ext4_shape_t;

// Checks the volume; on a refusal, `why` (if not NULL) gets a line saying what differs,
// without the way out (the caller's message adds `sd format`).
ext4_shape_t ext4_shape_check(const ext4_shape_want_t *want, ext4_shape_read_fn read, void *ctx,
                              char *why, size_t why_len);

// What the check also read, for a reader that never mounts (`sd trim`, files/trim.h): whether
// the superblock has needs-recovery set, and whether the journal's superblock says the log is
// not empty (its start is not 0). A volume unmounted cleanly has neither: lwext4 sets both at
// every writable mount and clears them at the journal's stop. Valid when the result is
// EXT4_SHAPE_OK (needs_recovery also for a refusal after the superblock's features).
typedef struct {
    bool needs_recovery;
    bool journal_in_use;
} ext4_shape_info_t;
ext4_shape_t ext4_shape_check_info(const ext4_shape_want_t *want, ext4_shape_read_fn read,
                                   void *ctx, char *why, size_t why_len, ext4_shape_info_t *info);

#endif
