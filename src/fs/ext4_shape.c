// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shape check (ext4_shape.h; docs/design/ext4.md §5.5). Offsets are the on-disk layout's
// (the kernel's Documentation/filesystems/ext4/), read with explicit byte order: nothing here
// trusts the volume's numbers before checking them.

#include "fs/ext4_shape.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Superblock at byte 1024 of the volume. Of its 1024 bytes only the first 256 are read: every
// field checked lies there.
#define SB_OFF              1024u
#define SB_SIZE             256u
#define SB_INODES_COUNT     0x00
#define SB_BLOCKS_COUNT     0x04
#define SB_FIRST_DATA_BLOCK 0x14
#define SB_LOG_BLOCK_SIZE   0x18
#define SB_BLOCKS_PER_GROUP 0x20
#define SB_INODES_PER_GROUP 0x28
#define SB_MAGIC            0x38
#define SB_REV_LEVEL        0x4C
#define SB_FIRST_INO        0x54
#define SB_INODE_SIZE       0x58
#define SB_FEATURE_COMPAT   0x5C
#define SB_FEATURE_INCOMPAT 0x60
#define SB_FEATURE_RO       0x64
#define SB_JOURNAL_INUM     0xE0
#define SB_JOURNAL_DEV      0xE4
#define SB_DESC_SIZE        0xFE

#define EXT4_MAGIC          0xEF53u

#define COMPAT_HAS_JOURNAL  0x0004u
#define COMPAT_DIR_INDEX    0x0020u
#define INCOMPAT_FILETYPE   0x0002u
#define INCOMPAT_RECOVER    0x0004u
#define INCOMPAT_EXTENTS    0x0040u
#define RO_SPARSE_SUPER     0x0001u
#define RO_LARGE_FILE       0x0002u

#define COMPAT_OK           (COMPAT_HAS_JOURNAL | COMPAT_DIR_INDEX)
#define INCOMPAT_NEED       (INCOMPAT_FILETYPE | INCOMPAT_EXTENTS)
#define RO_OK               (RO_SPARSE_SUPER | RO_LARGE_FILE)

#define INODE_SIZE          256u
#define JOURNAL_INO         8u

// Group descriptor (32 bytes without 64bit): the inode table's block.
#define BG_INODE_TABLE      0x08
#define BG_SIZE             32u

// Inode.
#define I_SIZE_LO           0x04
#define I_FLAGS             0x20
#define I_BLOCK             0x28
#define I_SIZE_HI           0x6C
#define I_FLAG_EXTENTS      0x00080000u

// Extent header and leaf entries, in i_block (60 bytes: the header and four entries).
#define EH_MAGIC            0xF30Au
#define EH_ENTRIES          0x02
#define EH_MAX              0x04
#define EH_DEPTH            0x06
#define EE_SIZE             12u
#define EE_BLOCK            0x00
#define EE_LEN              0x04
#define EE_START_HI         0x06
#define EE_START_LO         0x08
#define EE_INIT_MAX_LEN     32768u

// Journal superblock (big-endian), at the journal's first block.
#define JSB_MAGIC           0x00
#define JSB_BLOCKTYPE       0x04
#define JSB_BLOCKSIZE       0x0C
#define JSB_MAXLEN          0x10
#define JSB_FIRST           0x14
#define JSB_START           0x1C
#define JSB_FEATURE_INCOMPAT 0x28
#define JSB_SIZE            0x400u
#define JBD_MAGIC           0xC03B3998u
#define JBD_SB_V1           3u
#define JBD_SB_V2           4u
// What lwext4 understands of the journal's incompatible features: revoke, 64-bit block numbers,
// async commit, checksums v2 and v3. Anything else, refused.
#define JBD_INCOMPAT_KNOWN  0x1Fu

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24;
}

__attribute__((format(printf, 4, 5)))
static ext4_shape_t refuse(ext4_shape_t r, char *why, size_t why_len, const char *fmt, ...)
{
    if (why && why_len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(why, why_len, fmt, ap);
        va_end(ap);
    }
    return r;
}

// Names of the flags outside `ok` (or missing from `need`), for the message.
static void flag_names(char *out, size_t len, uint32_t bits, const char *const names[32])
{
    size_t at = 0;
    out[0] = '\0';
    for (unsigned i = 0; i < 32 && at + 1 < len; i++) {
        if (!(bits & (1u << i)))
            continue;
        int n;
        if (names[i])
            n = snprintf(out + at, len - at, "%s%s", at ? " " : "", names[i]);
        else
            n = snprintf(out + at, len - at, "%s0x%x", at ? " " : "", 1u << i);
        if (n < 0)
            break;
        at += (size_t)n < len - at ? (size_t)n : len - at - 1;
    }
}

static const char *const compat_names[32] = {
    [0] = "dir_prealloc", [1] = "imagic_inodes", [2] = "has_journal", [3] = "ext_attr",
    [4] = "resize_inode", [5] = "dir_index", [6] = "lazy_bg", [7] = "exclude_inode",
    [8] = "exclude_bitmap", [9] = "sparse_super2", [10] = "fast_commit",
    [11] = "stable_inodes", [12] = "orphan_file",
};
static const char *const incompat_names[32] = {
    [0] = "compression", [1] = "filetype", [2] = "needs_recovery", [3] = "journal_dev",
    [4] = "meta_bg", [6] = "extent", [7] = "64bit", [8] = "mmp", [9] = "flex_bg",
    [10] = "ea_inode", [12] = "dirdata", [13] = "metadata_csum_seed", [14] = "large_dir",
    [15] = "inline_data", [16] = "encrypt", [17] = "casefold",
};
static const char *const ro_names[32] = {
    [0] = "sparse_super", [1] = "large_file", [2] = "btree_dir", [3] = "huge_file",
    [4] = "gdt_csum", [5] = "dir_nlink", [6] = "extra_isize", [7] = "has_snapshot",
    [8] = "quota", [9] = "bigalloc", [10] = "metadata_csum", [11] = "replica",
    [12] = "read-only", [13] = "project", [14] = "shared_blocks", [15] = "verity",
    [16] = "orphan_present",
};

// What the journal's walk needs of the volume.
typedef struct {
    ext4_shape_read_fn read;
    void *ctx;
    uint32_t bs;
    uint32_t first;         // the first data block
    uint64_t blocks;        // the volume's block count
} geom_t;

static bool inside(const geom_t *g, uint64_t b)
{
    return b > g->first && b < g->blocks;
}

// An extent tree of depth 0 in i_block: the extents cover the file from its first block, in
// order, without holes, `count` blocks in all.
static ext4_shape_t journal_extents(const geom_t *g, const uint8_t *eh, uint64_t count,
                                    uint64_t *start0)
{
    uint16_t entries = le16(eh + EH_ENTRIES);
    if (le16(eh) != EH_MAGIC || le16(eh + EH_DEPTH) != 0 || entries == 0 ||
        entries > le16(eh + EH_MAX) || entries > 4)
        return EXT4_SHAPE_JOURNAL;
    uint64_t next = 0;
    for (unsigned i = 0; i < entries; i++) {
        const uint8_t *ee = eh + EE_SIZE * (i + 1);
        uint16_t len = le16(ee + EE_LEN);
        uint64_t start = le32(ee + EE_START_LO) | (uint64_t)le16(ee + EE_START_HI) << 32;
        if (len == 0 || len > EE_INIT_MAX_LEN || le32(ee + EE_BLOCK) != next ||
            !inside(g, start) || start + len > g->blocks)
            return EXT4_SHAPE_JOURNAL;
        if (i == 0)
            *start0 = start;
        next += len;
    }
    return next == count ? EXT4_SHAPE_OK : EXT4_SHAPE_JOURNAL;
}

// The pointers in block `blk`, 64 at a time, until `*left` blocks are accounted for; at level
// 1 each points to a block of pointers itself (a double-indirect block).
static ext4_shape_t walk_pointers(const geom_t *g, uint64_t blk, int level, uint64_t *left)
{
    uint8_t chunk[256];
    const uint32_t per = g->bs / 4;
    for (uint32_t i = 0; i < per && *left; i += sizeof chunk / 4) {
        if (!g->read(g->ctx, blk * g->bs + i * 4, chunk, sizeof chunk))
            return EXT4_SHAPE_IO;
        for (uint32_t j = 0; j < sizeof chunk / 4 && *left; j++) {
            uint64_t b = le32(chunk + 4 * j);
            if (!inside(g, b))
                return EXT4_SHAPE_JOURNAL;
            if (level == 0) {
                (*left)--;
                continue;
            }
            ext4_shape_t r = walk_pointers(g, b, level - 1, left);
            if (r != EXT4_SHAPE_OK)
                return r;
        }
    }
    return EXT4_SHAPE_OK;
}

// The old block map in i_block: twelve direct blocks, then the single- and double-indirect
// blocks. A journal that would need the triple-indirect one is longer than SOS makes.
static ext4_shape_t journal_map(const geom_t *g, const uint8_t *ib, uint64_t count,
                                uint64_t *start0)
{
    uint64_t left = count;
    *start0 = le32(ib);
    for (unsigned i = 0; i < 12 && left; i++, left--) {
        if (!inside(g, le32(ib + 4 * i)))
            return EXT4_SHAPE_JOURNAL;
    }
    for (int level = 0; level < 2 && left; level++) {
        uint64_t ind = le32(ib + 4 * (12 + level));
        if (!inside(g, ind))
            return EXT4_SHAPE_JOURNAL;
        ext4_shape_t r = walk_pointers(g, ind, level, &left);
        if (r != EXT4_SHAPE_OK)
            return r;
    }
    return left ? EXT4_SHAPE_JOURNAL : EXT4_SHAPE_OK;
}

ext4_shape_t ext4_shape_check_info(const ext4_shape_want_t *want, ext4_shape_read_fn read,
                                   void *ctx, char *why, size_t why_len, ext4_shape_info_t *info)
{
    uint8_t sb[SB_SIZE];
    if (info)
        *info = (ext4_shape_info_t){ 0 };
    char names[96];

    _Static_assert(SB_DESC_SIZE + 2 <= SB_SIZE, "the fields read lie in the bytes read");
    if (want->volume_bytes < SB_OFF + 1024)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len, "the partition is too small");
    if (!read(ctx, SB_OFF, sb, sizeof sb))
        return refuse(EXT4_SHAPE_IO, why, why_len, "the superblock can't be read");
    if (le16(sb + SB_MAGIC) != EXT4_MAGIC)
        return refuse(EXT4_SHAPE_NOT_EXT4, why, why_len, "not an ext4 volume");
    if (le32(sb + SB_REV_LEVEL) != 1)
        return refuse(EXT4_SHAPE_NOT_EXT4, why, why_len, "ext2 revision %u, not 1",
                      (unsigned)le32(sb + SB_REV_LEVEL));

    // Features first: the most likely difference on a card made elsewhere, and they say what
    // the rest of the superblock means.
    uint32_t compat = le32(sb + SB_FEATURE_COMPAT);
    uint32_t incompat = le32(sb + SB_FEATURE_INCOMPAT);
    uint32_t ro = le32(sb + SB_FEATURE_RO);
    if (info)
        info->needs_recovery = (incompat & INCOMPAT_RECOVER) != 0;
    if (incompat & ~(INCOMPAT_NEED | INCOMPAT_RECOVER)) {
        flag_names(names, sizeof names, incompat & ~(INCOMPAT_NEED | INCOMPAT_RECOVER),
                   incompat_names);
        return refuse(EXT4_SHAPE_FEATURES, why, why_len, "features SOS doesn't make: %s", names);
    }
    if (ro & ~RO_OK) {
        flag_names(names, sizeof names, ro & ~RO_OK, ro_names);
        return refuse(EXT4_SHAPE_FEATURES, why, why_len, "features SOS doesn't make: %s", names);
    }
    if (compat & ~COMPAT_OK) {
        flag_names(names, sizeof names, compat & ~COMPAT_OK, compat_names);
        return refuse(EXT4_SHAPE_FEATURES, why, why_len, "features SOS doesn't make: %s", names);
    }
    if ((incompat & INCOMPAT_NEED) != INCOMPAT_NEED || !(compat & COMPAT_HAS_JOURNAL)) {
        uint32_t missing_in = INCOMPAT_NEED & ~incompat;
        flag_names(names, sizeof names, missing_in, incompat_names);
        if (!(compat & COMPAT_HAS_JOURNAL)) {
            size_t at = strlen(names);
            snprintf(names + at, sizeof names - at, "%shas_journal", at ? " " : "");
        }
        return refuse(EXT4_SHAPE_FEATURES, why, why_len, "features SOS needs are missing: %s",
                      names);
    }

    uint32_t log = le32(sb + SB_LOG_BLOCK_SIZE);
    if (log > 6 || (1024u << log) != want->block_size)
        return refuse(EXT4_SHAPE_BLOCK_SIZE, why, why_len, "block size %s, this board makes %u",
                      log > 6 ? "out of range" : "differs", (unsigned)want->block_size);
    const uint32_t bs = want->block_size;
    if (le16(sb + SB_INODE_SIZE) != INODE_SIZE || le32(sb + SB_FIRST_INO) <= JOURNAL_INO)
        return refuse(EXT4_SHAPE_INODE_SIZE, why, why_len, "inode size %u, SOS makes %u",
                      (unsigned)le16(sb + SB_INODE_SIZE), INODE_SIZE);
    uint16_t desc = le16(sb + SB_DESC_SIZE);
    if (desc != 0 && desc != BG_SIZE)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len, "group descriptors of %u bytes",
                      (unsigned)desc);

    // Geometry: the blocks fit the partition, and the groups are as mkfs lays them out.
    uint64_t blocks = le32(sb + SB_BLOCKS_COUNT);
    uint32_t first = le32(sb + SB_FIRST_DATA_BLOCK);
    uint32_t per_group = le32(sb + SB_BLOCKS_PER_GROUP);
    uint32_t ino_per_group = le32(sb + SB_INODES_PER_GROUP);
    if (blocks == 0 || blocks > want->volume_bytes / bs)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len,
                      "%llu blocks of %u bytes don't fit the partition",
                      (unsigned long long)blocks, (unsigned)bs);
    if (first != (bs == 1024 ? 1u : 0u) || per_group != 8 * bs || ino_per_group == 0 ||
        ino_per_group > 8 * bs || ino_per_group % (bs / INODE_SIZE) != 0 || blocks <= first)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len, "block groups unlike SOS's");
    uint64_t groups = (blocks - first + per_group - 1) / per_group;
    if ((uint64_t)le32(sb + SB_INODES_COUNT) != groups * ino_per_group)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len, "inode count unlike SOS's");

    // The journal: inode 8 on this volume.
    if (le32(sb + SB_JOURNAL_INUM) != JOURNAL_INO || le32(sb + SB_JOURNAL_DEV) != 0)
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len, "the journal isn't inode 8 here");
    uint8_t buf[256];
    _Static_assert(sizeof buf >= BG_SIZE && sizeof buf >= INODE_SIZE, "buf holds both");
    if (!read(ctx, (uint64_t)(first + 1) * bs, buf, BG_SIZE))
        return refuse(EXT4_SHAPE_IO, why, why_len, "group 0's descriptor can't be read");
    uint64_t table = le32(buf + BG_INODE_TABLE);
    uint32_t table_blocks = ino_per_group * INODE_SIZE / bs;
    if (table <= first + 1 || table + table_blocks > blocks)
        return refuse(EXT4_SHAPE_GEOMETRY, why, why_len, "group 0's inode table is outside");
    if (!read(ctx, table * bs + (JOURNAL_INO - 1) * INODE_SIZE, buf, INODE_SIZE))
        return refuse(EXT4_SHAPE_IO, why, why_len, "the journal's inode can't be read");

    uint64_t size = le32(buf + I_SIZE_LO) | (uint64_t)le32(buf + I_SIZE_HI) << 32;
    if (size == 0 || size % bs != 0 || size / bs > want->journal_blocks)
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len,
                      "a journal of %llu bytes; SOS makes at most %llu",
                      (unsigned long long)size,
                      (unsigned long long)want->journal_blocks * bs);
    // Every block of the journal lies inside the volume, after the first data block: by its
    // extents (as Linux's mkfs.ext4 makes it) or its block map (as lwext4's ext4_mkfs() does).
    const geom_t g = {read, ctx, bs, first, blocks};
    uint64_t start0 = 0;
    ext4_shape_t r = le32(buf + I_FLAGS) & I_FLAG_EXTENTS
        ? journal_extents(&g, buf + I_BLOCK, size / bs, &start0)
        : journal_map(&g, buf + I_BLOCK, size / bs, &start0);
    if (r == EXT4_SHAPE_IO)
        return refuse(r, why, why_len, "the journal's block map can't be read");
    if (r != EXT4_SHAPE_OK)
        return refuse(r, why, why_len, "the journal's blocks unlike SOS's");
    const uint64_t next = size / bs;

    // The journal's own superblock, in its first block.
    uint8_t jsb[64];
    if (!read(ctx, start0 * bs, jsb, sizeof jsb))
        return refuse(EXT4_SHAPE_IO, why, why_len, "the journal's superblock can't be read");
    uint32_t jtype = be32(jsb + JSB_BLOCKTYPE);
    if (be32(jsb + JSB_MAGIC) != JBD_MAGIC || (jtype != JBD_SB_V1 && jtype != JBD_SB_V2))
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len, "no journal superblock");
    if (be32(jsb + JSB_BLOCKSIZE) != bs || be32(jsb + JSB_MAXLEN) == 0 ||
        be32(jsb + JSB_MAXLEN) > next || be32(jsb + JSB_FIRST) == 0 ||
        be32(jsb + JSB_FIRST) >= be32(jsb + JSB_MAXLEN))
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len, "the journal's superblock disagrees");
    const uint32_t jstart = be32(jsb + JSB_START);      // 0: nothing to replay
    if (jstart && (jstart < be32(jsb + JSB_FIRST) || jstart >= be32(jsb + JSB_MAXLEN)))
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len, "the journal starts outside itself");
    if (jtype == JBD_SB_V2 && (be32(jsb + JSB_FEATURE_INCOMPAT) & ~JBD_INCOMPAT_KNOWN))
        return refuse(EXT4_SHAPE_JOURNAL, why, why_len, "journal features SOS doesn't know");
    if (info)
        info->journal_in_use = jstart != 0;
    return EXT4_SHAPE_OK;
}

ext4_shape_t ext4_shape_check(const ext4_shape_want_t *want, ext4_shape_read_fn read, void *ctx,
                              char *why, size_t why_len)
{
    return ext4_shape_check_info(want, read, ctx, why, why_len, NULL);
}
