// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FS_EXT4_FORMAT_H
#define SOS_FS_EXT4_FORMAT_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/ext4_shape.h"

struct ext4_blockdev;

// The parameters `sd format` makes an ext4 volume with (docs/design/ext4.md §5.6). Phase 1
// measures them; §13's open question fixes them.
typedef struct {
    uint32_t block_size;        // bytes
    uint32_t journal_blocks;    // in blocks of block_size
    uint32_t bytes_per_inode;   // one inode per this much of the volume
    uint32_t min_inodes;
} ext4_format_params_t;

// This board's: 4 KB blocks, a 4 MB journal, an inode per 256 KB and at least 16,384
// (ext4.md §12, 8). The Pico 2 W's fallback, should its memory figures exceed the budget, is
// ext4_format_small.
extern const ext4_format_params_t ext4_format_default;
// 1 KB blocks with a 1 MB journal (1,024 blocks), measured beside the default (ext4.md §9).
extern const ext4_format_params_t ext4_format_small;

// `sd format inodes <KB>`'s range: one inode per this many KB of the volume. 4 KB is ext4's
// most with 4 KB blocks (an inode bitmap of one block: 32,768 inodes in a group of 128 MB); past
// 16 MB the floor of min_inodes decides on any card SOS takes. The shape check accepts any count
// in between (ext4_shape.c), so a card formatted with another ratio mounts as the default does.
#define EXT4_INODE_RATIO_MIN_KB 4u
#define EXT4_INODE_RATIO_MAX_KB 16384u

// The inodes ext4_format() asks ext4_mkfs() for on a volume of `volume_bytes`: one per
// bytes_per_inode, at least min_inodes, at most 2^32 - 1. ext4_mkfs() rounds it up to fill each
// group's inode table blocks (ext4_format_geometry() gives what it makes).
uint64_t ext4_format_inodes(const ext4_format_params_t *p, uint64_t volume_bytes);

// What ext4_format() makes on a volume of `volume_bytes`, worked out as ext4_mkfs() does it
// (lib/lwext4/src/ext4_mkfs.c: compute_inodes_per_group(), create_fs_aux_info()): the inodes
// asked for spread over the groups and rounded up to whole inode-table blocks, then a partial
// last group too small for its own metadata dropped, with its inodes. `sd format`'s question
// shows it; test_ext4 checks it against the superblocks of formatted volumes.
typedef struct {
    uint32_t groups;
    uint32_t inodes_per_group;
    uint64_t inodes;            // groups x inodes_per_group: the superblock's inode count
    uint64_t table_bytes;       // the inode tables: what the format writes, less its bitmaps
    bool floored;               // min_inodes set the count, not bytes_per_inode
} ext4_format_geometry_t;
ext4_format_geometry_t ext4_format_geometry(const ext4_format_params_t *p, uint64_t volume_bytes);

// What the shape check accepts for a volume of `volume_bytes` that `p` made.
ext4_shape_want_t ext4_format_want(const ext4_format_params_t *p, uint64_t volume_bytes);

// Formats the whole block device: ext4 with the journal, the features lwext4 makes and no
// others, `uuid` as the volume's UUID and `hash_seed` as its directory hash's seed (random
// words from `sd format`; NULL keeps lwext4's fixed seed, for tests). Returns lwext4's error
// number (EOK, 0, on success).
int ext4_format(struct ext4_blockdev *bd, const ext4_format_params_t *p,
                const uint8_t uuid[16], const uint32_t hash_seed[4]);

// `sd format`'s partition table (ext4.md §5.6): one partition over the card from 4 MB
// (EXT4_PART_START sectors, aligned as FatFs's format aligned), type 0x83 (Linux), with LBA-only
// CHS fields, `disk_id` as the disk's signature. Fills `mbr` (512 bytes) and gives the
// partition's first sector and length. False, `mbr` untouched, for a volume too small for one of
// EXT4_PART_MIN sectors or too large for a table of 32-bit sectors.
#define EXT4_PART_START 8192u
#define EXT4_PART_MIN   (64u * 2048u)       // 64 MB
bool ext4_part_table(uint8_t mbr[512], uint64_t volume_sectors, uint32_t disk_id,
                     uint64_t *start, uint64_t *count);

// The partition a volume's sector 0 names: its first entry, when the sector holds a table
// (0x55AA) whose first entry is used and lies inside the volume; else the whole volume. As the
// card's glue reads it (ext4_card.c).
void ext4_part_find(const uint8_t mbr[512], uint64_t volume_sectors, uint64_t *start,
                    uint64_t *count);

// The hash by which a directory's index finds a name (`len` of 1 to 255 bytes), for `sd check`
// (files/fscheck.c): `version` is the index's own, 0 to 2, `seed` the superblock's s_hash_seed,
// and `unsigned_chars` its flag of that name. False: no such version or length.
bool ext4_format_name_hash(const uint8_t *name, uint32_t len, const uint8_t seed[16],
                           uint8_t version, bool unsigned_chars, uint32_t *hash);

#endif
