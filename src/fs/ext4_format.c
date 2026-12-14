// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Formatting with SOS's parameters (ext4_format.h).

#include "fs/ext4_format.h"

#include <string.h>

#include <ext4.h>
#include <ext4_mkfs.h>

#include "fs/ext4_mem.h"

const ext4_format_params_t ext4_format_default = {
    .block_size = 4096,
    .journal_blocks = 1024,
    .bytes_per_inode = 256u << 10,
    .min_inodes = 16384,
};

const ext4_format_params_t ext4_format_small = {
    .block_size = 1024,
    .journal_blocks = 1024,
    .bytes_per_inode = 256u << 10,
    .min_inodes = 16384,
};

ext4_shape_want_t ext4_format_want(const ext4_format_params_t *p, uint64_t volume_bytes)
{
    return (ext4_shape_want_t){
        .block_size = p->block_size,
        .journal_blocks = p->journal_blocks,
        .volume_bytes = volume_bytes,
    };
}

int ext4_format(struct ext4_blockdev *bd, const ext4_format_params_t *p, const uint8_t uuid[16],
                const uint32_t hash_seed[4])
{
    // ext4_mkfs() keeps its file system's state here for the call only: 1.1 KB, on the heap
    // and counted with the rest (ext4_mem.h).
    struct ext4_fs *fs = ext4_user_calloc(1, sizeof *fs);
    if (!fs)
        return ENOMEM;
    uint64_t bytes = bd->part_size;
    uint64_t inodes = bytes / p->bytes_per_inode;
    if (inodes < p->min_inodes)
        inodes = p->min_inodes;
    if (inodes > UINT32_MAX)
        inodes = UINT32_MAX;
    struct ext4_mkfs_info info = {
        .block_size = p->block_size,
        .journal_blocks = p->journal_blocks,
        .inodes = (uint32_t)inodes,
        .inode_size = 256,
        .journal = true,
    };
    memcpy(info.uuid, uuid, sizeof info.uuid);
    if (hash_seed)
        memcpy(info.hash_seed, hash_seed, sizeof info.hash_seed);
    ext4_mem_big = p->block_size;
    int r = ext4_mkfs(fs, bd, &info, F_SET_EXT4);
    ext4_user_free(fs);
    return r;
}
