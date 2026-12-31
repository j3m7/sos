// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Formatting with SOS's parameters (ext4_format.h).

#include "fs/ext4_format.h"

#include <string.h>

#include <ext4.h>
#include <ext4_hash.h>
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

uint64_t ext4_format_inodes(const ext4_format_params_t *p, uint64_t volume_bytes)
{
    uint64_t inodes = volume_bytes / p->bytes_per_inode;
    if (inodes < p->min_inodes)
        inodes = p->min_inodes;
    if (inodes > UINT32_MAX)
        inodes = UINT32_MAX;
    return inodes;
}

// ext4_sb_sparse(): the groups holding a superblock backup with sparse_super (0, 1 and the
// powers of 3, 5 and 7).
static bool group_has_super(uint32_t g)
{
    if (g <= 1)
        return true;
    if (!(g & 1))
        return false;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t n = base;
        while (n < g)
            n *= base;
        if (n == g)
            return true;
    }
    return false;
}

ext4_format_geometry_t ext4_format_geometry(const ext4_format_params_t *p, uint64_t volume_bytes)
{
    ext4_format_geometry_t g = { 0 };
    const uint32_t bs = p->block_size, inode_size = 256, desc_size = 32;
    const uint64_t bpg = 8ull * bs;
    uint64_t len = volume_bytes & ~((uint64_t)bs - 1);
    uint64_t blocks = len / bs;
    if (!blocks)
        return g;
    uint64_t asked = ext4_format_inodes(p, volume_bytes);    // as ext4_format() asks
    g.floored = volume_bytes / p->bytes_per_inode < p->min_inodes;
    // compute_inodes_per_group(): over every group, the last partial one included.
    uint64_t all = (blocks + bpg - 1) / bpg;
    uint32_t align = bs / inode_size < 8 ? 8 : bs / inode_size;
    uint64_t ipg = (asked + all - 1) / all;
    ipg = (ipg + align - 1) / align * align;
    // create_fs_aux_info(): the groups counted from the first data block, and the last dropped
    // when it can't hold its bitmaps, inode table and (in a backup group) superblock and
    // descriptors.
    uint64_t first = bs > 1024 ? 0 : 1;
    uint64_t groups = (blocks - first + bpg - 1) / bpg;
    uint64_t table_blocks = (ipg * inode_size + bs - 1) / bs;
    uint64_t last = (blocks - first) % bpg;
    uint64_t header = 2 + table_blocks;
    if (group_has_super((uint32_t)(groups - 1)))
        header += 1 + (groups * desc_size + bs - 1) / bs;
    if (last > 0 && last < header)
        groups--;
    g.groups = (uint32_t)groups;
    g.inodes_per_group = (uint32_t)ipg;
    g.inodes = groups * ipg;
    g.table_bytes = groups * table_blocks * bs;
    return g;
}

int ext4_format(struct ext4_blockdev *bd, const ext4_format_params_t *p, const uint8_t uuid[16],
                const uint32_t hash_seed[4])
{
    // ext4_mkfs() keeps its file system's state here for the call only: 1.1 KB, on the heap
    // and counted with the rest (ext4_mem.h).
    struct ext4_fs *fs = ext4_user_calloc(1, sizeof *fs);
    if (!fs)
        return ENOMEM;
    uint64_t inodes = ext4_format_inodes(p, bd->part_size);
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
    // The journal's transactions are numbered from the UUID's first four bytes, a new start at
    // each format: ext4_mkfs() writes the journal's superblock only, and the blocks after it
    // keep the last volume's transactions. Numbered from 1 each time, as upstream does, a
    // replay after a reset ran on from the new volume's last transaction into the old volume's
    // next ones and wrote them back (seen on dev-3 after a reset during `sd format`'s layout).
    // Linux's mke2fs zeroes the journal by default instead (here 4 MB, 1024 blocks, at each
    // format).
    info.journal_sequence = (uint32_t)uuid[0] | (uint32_t)uuid[1] << 8 |
                            (uint32_t)uuid[2] << 16 | (uint32_t)uuid[3] << 24;
    ext4_mem_big = p->block_size;
    int r = ext4_mkfs(fs, bd, &info, F_SET_EXT4);
    ext4_user_free(fs);
    return r;
}

static void le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t le32_get(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool ext4_part_table(uint8_t mbr[512], uint64_t volume_sectors, uint32_t disk_id,
                     uint64_t *start, uint64_t *count)
{
    if (volume_sectors < (uint64_t)EXT4_PART_START + EXT4_PART_MIN ||
        volume_sectors > UINT32_MAX)
        return false;
    memset(mbr, 0, 512);
    le32_put(mbr + 440, disk_id);
    uint8_t *e = mbr + 446;
    e[0] = 0x00;                            // not bootable
    e[1] = 0xFE;                            // CHS: past what CHS holds, LBA only
    e[2] = 0xFF;
    e[3] = 0xFF;
    e[4] = 0x83;                            // Linux
    e[5] = 0xFE;
    e[6] = 0xFF;
    e[7] = 0xFF;
    *start = EXT4_PART_START;
    *count = volume_sectors - EXT4_PART_START;
    le32_put(e + 8, (uint32_t)*start);
    le32_put(e + 12, (uint32_t)*count);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    return true;
}

void ext4_part_find(const uint8_t mbr[512], uint64_t volume_sectors, uint64_t *start,
                    uint64_t *count)
{
    *start = 0;
    *count = volume_sectors;
    const uint8_t *e = mbr + 446;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA || e[4] == 0)
        return;
    uint64_t s = le32_get(e + 8), n = le32_get(e + 12);
    if (s > 0 && n > 0 && s < volume_sectors && n <= volume_sectors - s) {
        *start = s;
        *count = n;
    }
}

bool ext4_format_name_hash(const uint8_t *name, uint32_t len, const uint8_t seed[16],
                           uint8_t version, bool unsigned_chars, uint32_t *hash) {
    uint32_t words[4], minor;
    memcpy(words, seed, sizeof words);
    if (version > EXT2_HTREE_TEA || len == 0 || len > 255)
        return false;
    int v = version + (unsigned_chars ? EXT2_HTREE_LEGACY_UNSIGNED : 0);
    return ext2_htree_hash((const char *)name, (int)len, words, v, hash, &minor) == EOK;
}
