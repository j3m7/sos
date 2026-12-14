// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FS_EXT4_FORMAT_H
#define SOS_FS_EXT4_FORMAT_H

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

// What the shape check accepts for a volume of `volume_bytes` that `p` made.
ext4_shape_want_t ext4_format_want(const ext4_format_params_t *p, uint64_t volume_bytes);

// Formats the whole block device: ext4 with the journal, the features lwext4 makes and no
// others, `uuid` as the volume's UUID and `hash_seed` as its directory hash's seed (random
// words from `sd format`; NULL keeps lwext4's fixed seed, for tests). Returns lwext4's error
// number (EOK, 0, on success).
int ext4_format(struct ext4_blockdev *bd, const ext4_format_params_t *p,
                const uint8_t uuid[16], const uint32_t hash_seed[4]);

#endif
