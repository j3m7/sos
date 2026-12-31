// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ext4 check's reading and judging (fscheck.h). On-disk offsets are the kernel's
// Documentation/filesystems/ext4/, read with explicit byte order. The volume's shape (4 KB
// blocks, 256-byte inodes, 32-byte descriptors, no flex_bg, meta_bg, 64bit or checksums) is what
// fs/ext4_shape.c has already accepted; every other number is checked before it is used.

#include "files/fscheck.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"

#define BLOCK                   FSCHECK_BLOCK
#define SPB                     (BLOCK / FSCHECK_SECTOR)
#define BLOCKS_PER_GROUP        (8u * BLOCK)
#define NOWHERE                 UINT64_MAX      // a buffer that holds nothing yet

#define SB_OFF                  1024u
#define SB_SIZE                 356u            // to the end of SB_FLAGS
#define SB_INODES_COUNT         0x00
#define SB_BLOCKS_COUNT         0x04
#define SB_FREE_INODES          0x10
#define SB_INODES_PER_GROUP     0x28
#define SB_STATE                0x3A
#define SB_FIRST_INO            0x54
#define SB_FEATURE_RO           0x64
#define SB_RESERVED_GDT         0xCE
#define SB_HASH_SEED            0xEC
#define SB_FLAGS                0x160
#define SB_FLAG_UNSIGNED_HASH   0x0002u
#define SB_STATE_ERROR          0x0002u
#define RO_SPARSE_SUPER         0x0001u

#define BG_BLOCK_BITMAP         0x00
#define BG_INODE_BITMAP         0x04
#define BG_INODE_TABLE          0x08
#define BG_FREE_BLOCKS          0x0C
#define BG_FREE_INODES          0x0E
#define BG_USED_DIRS            0x10
#define BG_FLAGS                0x12
#define BG_INODE_UNINIT         0x0001u
#define BG_BLOCK_UNINIT         0x0002u
#define BG_SIZE                 32u

#define INODE_SIZE              256u
#define INODES_PER_BLOCK        (BLOCK / INODE_SIZE)
#define I_MODE                  0x00
#define I_SIZE_LO               0x04
#define I_LINKS                 0x1A
#define I_BLOCKS_LO             0x1C
#define I_FLAGS                 0x20
#define I_BLOCK                 0x28
#define I_FILE_ACL              0x68
#define I_SIZE_HI               0x6C
#define I_BLOCKS_HI             0x74
#define I_BLOCK_SIZE            60u
#define I_FLAG_INDEX            0x00001000u
#define I_FLAG_EXTENTS          0x00080000u
#define ROOT_INO                2u
#define JOURNAL_INO             8u

#define MODE_TYPE               0xF000u
#define MODE_FIFO               0x1000u
#define MODE_CHAR               0x2000u
#define MODE_DIR                0x4000u
#define MODE_BLOCK              0x6000u
#define MODE_FILE               0x8000u
#define MODE_LINK               0xA000u
#define MODE_SOCKET             0xC000u

#define EH_MAGIC                0xF30Au
#define EH_ENTRIES              0x02
#define EH_MAX                  0x04
#define EH_DEPTH                0x06
#define EE_SIZE                 12u
#define EE_LEN                  0x04            // an extent's
#define EE_START_HI             0x06
#define EE_START_LO             0x08
#define EI_LEAF_LO              0x04            // an index entry's
#define EI_LEAF_HI              0x08
#define EE_INIT_MAX_LEN         32768u
#define EXTENT_DEPTH_MAX        5u
#define LBLOCK_END              (1ull << 32)    // past the last logical block a file can have
#define MAP_BLOCKS              (12 + 1024ull + (1ull << 20) + (1ull << 30))  // by a block map

#define DE_REC_LEN              0x04
#define DE_NAME_LEN             0x06
#define DE_TYPE                 0x07
#define DE_NAME                 0x08
#define DX_ROOT_INFO            0x18            // after "." and ".."
#define DX_ROOT_ENTRIES         0x20
#define DX_NODE_ENTRIES         0x08
#define DX_NODE_MAX             ((BLOCK - DX_NODE_ENTRIES) / 8u)
#define DX_HASH_MAX             2u              // legacy, half MD4, TEA
_Static_assert((BLOCK - DX_ROOT_ENTRIES) / 8u == FSCHECK_DX_MAX, "the root's room");
#define DIR_BLOCKS_MAX          (0x80000000ull / BLOCK)     // 2 GB: ext4's limit without large_dir

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool bit_set(const uint8_t *bm, uint32_t i) {
    return ((unsigned)bm[i >> 3] >> (i & 7)) & 1u;
}

// --- what it says ------------------------------------------------------------------------------

__attribute__((format(printf, 2, 3)))
static void problem(fscheck_t *c, const char *fmt, ...) {
    if (c->naming)
        return;                                 // said in the first walk
    c->problems++;
    if (c->listed >= FSCHECK_LINES_MAX || !c->line)
        return;
    c->listed++;
    char text[FSCHECK_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    c->line(c->ctx, text);
}

__attribute__((format(printf, 2, 3)))
static fscheck_result_t refuse(fscheck_t *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->why, sizeof c->why, fmt, ap);
    va_end(ap);
    return FSCHECK_REFUSED;
}

// --- reading -----------------------------------------------------------------------------------

static bool going(fscheck_t *c) {
    if (c->end == FSCHECK_DONE && c->stop && c->stop(c->ctx))
        c->end = FSCHECK_STOPPED;
    return c->end == FSCHECK_DONE;
}

// Sectors of the partition. A failed read is counted; FSCHECK_GIVE_UP in a row end the check.
static bool read_sectors(fscheck_t *c, uint64_t at, uint32_t n, uint8_t *buf) {
    if (!going(c))
        return false;
    if (at > c->part_sectors || n > c->part_sectors - at)
        return false;
    if (c->beat)
        c->beat(c->ctx);
    if (c->read(c->ctx, c->part_start + at, n, buf)) {
        c->bad_reads = 0;
        return true;
    }
    if (++c->bad_reads >= FSCHECK_GIVE_UP)
        c->end = FSCHECK_UNREADABLE;
    return false;
}

// A block (or, for the descriptors, the sector's block) that failed: a card takes seconds over each
// try, and one bad block that many inodes need mustn't pass for a card that stopped answering.
static bool failed_before(const fscheck_t *c, uint64_t block) {
    for (uint32_t i = 0; i < c->nfailed; i++)
        if (c->failed[i] == block)
            return true;
    return false;
}

static void read_failed(fscheck_t *c, uint64_t block, const char *what) {
    if (c->end == FSCHECK_STOPPED)
        return;
    problem(c, "block %llu (%s) can't be read", (unsigned long long)block, what);
    if (c->nfailed < FSCHECK_FAILED_MAX)
        c->failed[c->nfailed++] = block;
}

// A block into one of the buffers. A block that can't be read is a problem, said here, once.
static bool read_block(fscheck_t *c, uint64_t block, uint8_t *buf, const char *what) {
    if (failed_before(c, block))
        return false;
    if (block < c->blocks && read_sectors(c, block * SPB, SPB, buf))
        return true;
    read_failed(c, block, what);
    return false;
}

// The same for a block kept between look-ups: `at` says which one `buf` holds.
static bool keep_block(fscheck_t *c, uint64_t block, uint8_t *buf, uint64_t *at, const char *what) {
    if (*at == block)
        return true;
    *at = NOWHERE;
    if (!read_block(c, block, buf, what))
        return false;
    *at = block;
    return true;
}

static bool shape_read(void *ctx, uint64_t off, void *out, size_t len) {
    fscheck_t *c = ctx;
    uint8_t *dst = out;
    while (len) {
        size_t at = (size_t)(off % FSCHECK_SECTOR);
        size_t n = FSCHECK_SECTOR - at < len ? FSCHECK_SECTOR - at : len;
        if (!read_sectors(c, off / FSCHECK_SECTOR, 1, c->buf->desc))
            return false;
        memcpy(dst, c->buf->desc + at, n);
        dst += n;
        off += n;
        len -= n;
    }
    return true;
}

// --- the full check's tables -------------------------------------------------------------------

static void doubt(fscheck_t *c, unsigned what) {
    c->unsure |= what;
}

// The slot of a directory, made if it is new. NULL: no room, with more directories on the volume
// than its descriptors count.
static fscheck_dir_t *dir_slot(fscheck_t *c, uint32_t ino, bool make) {
    uint32_t at = (uint32_t)((uint64_t)(ino * 2654435761u) * c->dir_slots >> 32);
    for (uint32_t i = 0; i < c->dir_slots; i++) {
        fscheck_dir_t *d = &c->dirs[at];
        if (d->ino == ino)
            return d;
        if (d->ino == 0) {
            if (!make)
                return NULL;
            d->ino = ino;
            return d;
        }
        at = at + 1 < c->dir_slots ? at + 1 : 0;
    }
    if (make)
        doubt(c, FSCHECK_UNSURE_NAMES);
    return NULL;
}

// The directory being checked has an entry for `ino`, in use, a directory or not.
static void named(fscheck_t *c, uint32_t ino, bool is_dir, bool dot, bool dotdot) {
    if (!c->full || (c->unsure & FSCHECK_UNSURE_NAMES))
        return;                                 // the names' tables won't be judged
    c->links[ino - 1]++;
    if (dotdot) {
        fscheck_dir_t *d = dir_slot(c, c->in.ino, true);
        if (d)
            d->dotdot = ino;
    } else if (!dot && is_dir) {
        fscheck_dir_t *d = dir_slot(c, ino, true);
        if (d && (d->named_by || ino == ROOT_INO))
            problem(c, "directory %u: directories %u and %u both name it", (unsigned)ino,
                    (unsigned)(ino == ROOT_INO ? ROOT_INO : d->named_by), (unsigned)c->in.ino);
        else if (d)
            d->named_by = c->in.ino;
    }
}

// The inode being checked holds these blocks; those held already are noted (naming them takes a
// second walk, made only then), and in that walk the first to hold them is.
static void hold(fscheck_t *c, uint32_t block, uint32_t len) {
    if (c->naming) {
        for (uint32_t i = 0; i < c->nshared; i++)
            if (!c->shared[i].first && c->shared[i].start >= block &&
                c->shared[i].start - block < len)
                c->shared[i].first = c->in.ino;
        return;
    }
    bool run = false;                           // the last block was a shared one, noted
    for (uint32_t b = block; b < block + len; b++) {
        if (b % 8 == 0 && block + len - b >= 8 && c->held[b / 8] == 0) {
            c->held[b / 8] = 0xFF;
            b += 7;
            run = false;
            continue;
        }
        if (!bit_set(c->held, b)) {
            c->held[b / 8] |= (uint8_t)(1u << b % 8);
            run = false;
        } else if (run) {
            c->shared[c->nshared - 1].len++;
        } else if (c->nshared < FSCHECK_SHARED_MAX) {
            c->shared[c->nshared].start = b;
            c->shared[c->nshared].len = 1;
            c->shared[c->nshared].first = 0;
            c->shared[c->nshared++].second = c->in.ino;
            run = true;
        } else {
            c->shared_more++;
        }
    }
}

// --- groups ------------------------------------------------------------------------------------

typedef struct {
    uint64_t first;                     // its first block
    uint32_t blocks;
    uint32_t prefix;                    // the superblock's and descriptors' copies at its start
    uint32_t block_bitmap, inode_bitmap, inode_table;
    uint32_t free_blocks, free_inodes, used_dirs;
    uint16_t flags;
    bool placed;                        // its structures lie inside it, apart from each other
} group_t;

static bool has_super(const fscheck_t *c, uint32_t g) {
    if (g <= 1 || !c->sparse)
        return true;
    for (uint32_t p = 3; p <= 7; p += 2)
        for (uint64_t q = p; q <= g; q *= p)
            if (q == g)
                return true;
    return false;
}

static bool in_table(const fscheck_t *c, uint32_t block, uint32_t table) {
    return block >= table && block - table < c->table_blocks;
}

// Group g's descriptor, from the one sector of them kept. Its problems are group_check()'s to say.
static bool group_get(fscheck_t *c, uint32_t g, group_t *gr) {
    uint64_t sector = SPB + g / (FSCHECK_SECTOR / BG_SIZE);       // from block 1
    if (c->at_desc != sector) {
        c->at_desc = NOWHERE;
        if (failed_before(c, sector / SPB))
            return false;
        if (!read_sectors(c, sector, 1, c->buf->desc)) {
            read_failed(c, sector / SPB, "group descriptors");
            return false;
        }
        c->at_desc = sector;
    }
    const uint8_t *d = c->buf->desc + g % (FSCHECK_SECTOR / BG_SIZE) * BG_SIZE;
    gr->first = (uint64_t)g * BLOCKS_PER_GROUP;
    uint64_t left = c->blocks - gr->first;
    gr->blocks = left < BLOCKS_PER_GROUP ? (uint32_t)left : BLOCKS_PER_GROUP;
    gr->prefix = has_super(c, g) ? 1 + c->gdt_blocks + c->reserved_gdt : 0;
    gr->block_bitmap = le32(d + BG_BLOCK_BITMAP);
    gr->inode_bitmap = le32(d + BG_INODE_BITMAP);
    gr->inode_table = le32(d + BG_INODE_TABLE);
    gr->free_blocks = le16(d + BG_FREE_BLOCKS);
    gr->free_inodes = le16(d + BG_FREE_INODES);
    gr->used_dirs = le16(d + BG_USED_DIRS);
    gr->flags = le16(d + BG_FLAGS);
    uint64_t lo = gr->first + gr->prefix, hi = gr->first + gr->blocks;
    gr->placed = gr->block_bitmap >= lo && gr->block_bitmap < hi && gr->inode_bitmap >= lo &&
                 gr->inode_bitmap < hi && gr->inode_table >= lo &&
                 (uint64_t)gr->inode_table + c->table_blocks <= hi &&
                 gr->block_bitmap != gr->inode_bitmap &&
                 !in_table(c, gr->block_bitmap, gr->inode_table) &&
                 !in_table(c, gr->inode_bitmap, gr->inode_table);
    return true;
}

// Does [start, start + len) touch a group's own structures? Else its blocks must be in use by
// their groups' bitmaps, which is said here: the next file written could take them.
static bool hits_structures(fscheck_t *c, uint64_t start, uint64_t len) {
    bool said = false;
    uint32_t last = (uint32_t)((start + len - 1) / BLOCKS_PER_GROUP);
    for (uint32_t g = (uint32_t)(start / BLOCKS_PER_GROUP); g <= last; g++) {
        group_t gr;
        if (!group_get(c, g, &gr))
            return false;
        uint64_t end = start + len;
        if (start < gr.first + gr.prefix && end > gr.first)
            return true;
        if (gr.placed &&
            ((gr.block_bitmap >= start && gr.block_bitmap < end) ||
             (gr.inode_bitmap >= start && gr.inode_bitmap < end) ||
             (start < (uint64_t)gr.inode_table + c->table_blocks && end > gr.inode_table)))
            return true;
        if (!gr.placed || said)
            continue;                           // its bitmap's place isn't known; said already
        if (!keep_block(c, gr.block_bitmap, c->buf->claimed, &c->at_claimed, "a block bitmap"))
            continue;
        uint64_t from = start > gr.first ? start : gr.first;
        uint64_t to = end < gr.first + gr.blocks ? end : gr.first + gr.blocks;
        for (uint64_t b = from; b < to && !said; b++)
            if (!bit_set(c->buf->claimed, (uint32_t)(b - gr.first))) {
                problem(c, "inode %u: its block %llu is free by the bitmap", (unsigned)c->in.ino,
                        (unsigned long long)b);
                said = true;
            }
    }
    return false;
}

// The group's block bitmap against itself and its descriptor.
static void group_blocks(fscheck_t *c, uint32_t g, const group_t *gr) {
    uint8_t *bm = c->buf->bitmap;
    c->at_bitmap = NOWHERE;
    if (!read_block(c, gr->block_bitmap, bm, "a block bitmap"))
        return;
    bool own = bit_set(bm, (uint32_t)(gr->block_bitmap - gr->first)) &&
               bit_set(bm, (uint32_t)(gr->inode_bitmap - gr->first));
    for (uint32_t i = 0; i < gr->prefix && own; i++)
        own = bit_set(bm, i);
    for (uint32_t i = 0; i < c->table_blocks && own; i++)
        own = bit_set(bm, (uint32_t)(gr->inode_table - gr->first) + i);
    if (!own)
        problem(c, "group %u: its block bitmap shows its own structures free", (unsigned)g);
    uint32_t free = 0;
    for (uint32_t i = 0; i < gr->blocks; i++)
        free += !bit_set(bm, i);
    // Without group checksums the two "never used" flags mean nothing, and Linux and lwext4 pass over
    // them (lib/lwext4/SOS-CHANGES.md). They come from a damaged descriptor all the same.
    if ((gr->flags & BG_BLOCK_UNINIT) && free + gr->prefix + 2 + c->table_blocks < gr->blocks)
        problem(c, "group %u: its descriptor says its blocks were never used", (unsigned)g);
    if (free != gr->free_blocks)
        problem(c, "group %u: %u blocks free in its bitmap, %u by its descriptor", (unsigned)g,
                (unsigned)free, (unsigned)gr->free_blocks);
    for (uint32_t i = gr->blocks; i < BLOCKS_PER_GROUP; i++)
        if (!bit_set(bm, i)) {
            problem(c, "group %u: its block bitmap shows blocks past the volume's end free",
                    (unsigned)g);
            break;
        }
}

// The group's inode bitmap, into buf->inodes. False: no inode of the group is to be checked.
static bool group_inodes(fscheck_t *c, uint32_t g, const group_t *gr) {
    uint8_t *bm = c->buf->inodes;
    if (!read_block(c, gr->inode_bitmap, bm, "an inode bitmap"))
        return false;
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->inodes_per_group; i++)
        n += !bit_set(bm, i);
    if ((gr->flags & BG_INODE_UNINIT) && n < c->inodes_per_group)
        problem(c, "group %u: its descriptor says its inodes were never used", (unsigned)g);
    if (n != gr->free_inodes)
        problem(c, "group %u: %u inodes free in its bitmap, %u by its descriptor", (unsigned)g,
                (unsigned)n, (unsigned)gr->free_inodes);
    if (g == 0 && !bit_set(bm, ROOT_INO - 1)) {
        problem(c, "the root directory (inode 2) is free by the inode bitmap: it isn't checked");
        doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
    }
    if (g == 0 && !bit_set(bm, JOURNAL_INO - 1)) {      // no directory names it, to show it
        problem(c, "the journal (inode 8) is free by the inode bitmap: it isn't checked");
        doubt(c, FSCHECK_UNSURE_BLOCKS);
    }
    for (uint32_t i = c->inodes_per_group; i < 8 * BLOCK; i++)
        if (!bit_set(bm, i)) {
            problem(c, "group %u: its inode bitmap shows inodes past its last one free",
                    (unsigned)g);
            break;
        }
    return true;
}

// --- directories -------------------------------------------------------------------------------

static unsigned type_of(uint16_t mode) {        // a directory entry's type for an inode's mode
    switch (mode & MODE_TYPE) {
    case MODE_FILE: return 1;
    case MODE_DIR: return 2;
    case MODE_CHAR: return 3;
    case MODE_BLOCK: return 4;
    case MODE_FIFO: return 5;
    case MODE_SOCKET: return 6;
    case MODE_LINK: return 7;
    default: return 0;
    }
}

// A name for a line: cut, and with anything but printable ASCII as '?'.
#define NAME_SHOWN 32u
static const char *shown(char out[NAME_SHOWN + 4], const uint8_t *name, uint32_t len) {
    uint32_t n = len < NAME_SHOWN ? len : NAME_SHOWN;
    for (uint32_t i = 0; i < n; i++)
        out[i] = name[i] >= 0x20 && name[i] < 0x7F ? (char)name[i] : '?';
    memcpy(out + n, len > n ? "..." : "", len > n ? 4 : 1);
    return out;
}

typedef enum { NAMED_OK, NAMED_FREE, NAMED_UNKNOWN } named_t;

// The mode of an inode that an entry names, and whether its group's bitmap has it in use.
// UNKNOWN: its group is damaged, which is said where that is checked, or a read failed, said by it.
static named_t named_inode(fscheck_t *c, uint32_t ino, uint16_t *mode) {
    uint32_t g = (ino - 1) / c->inodes_per_group, i = (ino - 1) % c->inodes_per_group;
    group_t gr;
    if (!group_get(c, g, &gr) || !gr.placed)
        return NAMED_UNKNOWN;
    if (!keep_block(c, gr.inode_bitmap, c->buf->bitmap, &c->at_bitmap, "an inode bitmap"))
        return NAMED_UNKNOWN;
    if (!bit_set(c->buf->bitmap, i))
        return NAMED_FREE;
    uint64_t block = (uint64_t)gr.inode_table + i / INODES_PER_BLOCK;
    if (!keep_block(c, block, c->buf->named, &c->at_named, "an inode table's"))
        return NAMED_UNKNOWN;
    *mode = le16(c->buf->named + i % INODES_PER_BLOCK * INODE_SIZE + I_MODE);
    return NAMED_OK;
}

// A block of an index: `limit` and `count`, and the blocks its entries name. The first entry's
// hash is where limit and count are, so the order starts at the second.
static bool dx_entries(fscheck_t *c, const uint8_t *en, uint32_t room, uint64_t lblk) {
    uint32_t limit = le16(en), count = le16(en + 2);
    if (limit != room || count == 0 || count > limit) {
        problem(c, "directory %u: its index block %llu has %u entries of %u (room for %u)",
                (unsigned)c->in.ino, (unsigned long long)lblk, (unsigned)count, (unsigned)limit,
                (unsigned)room);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t to = le32(en + 8 * i + 4);
        if (to == 0 || to >= c->in.dir_blocks || to == lblk) {
            problem(c, "directory %u: its index block %llu names block %u, of %llu",
                    (unsigned)c->in.ino, (unsigned long long)lblk, (unsigned)to,
                    (unsigned long long)c->in.dir_blocks);
            return false;
        }
        if (i > 1 && le32(en + 8 * i) < le32(en + 8 * (i - 1))) {
            problem(c, "directory %u: its index block %llu is out of order", (unsigned)c->in.ino,
                    (unsigned long long)lblk);
            return false;
        }
    }
    return true;
}

static void dx_root(fscheck_t *c, const uint8_t *b) {
    const uint8_t *info = b + DX_ROOT_INFO;
    c->in.dx_count = 0;
    c->in.dx_levels = 0;
    c->in.dx_version = info[4];
    // "." takes 12 bytes and ".." the rest of the block; its room holds the index.
    if (le16(b + DE_REC_LEN) != 12 || le16(b + 12 + DE_REC_LEN) != BLOCK - 12 || le32(info) != 0 ||
        info[4] > DX_HASH_MAX || info[5] != 8 || info[6] > 1) {
        problem(c, "directory %u: its index's root is damaged", (unsigned)c->in.ino);
        return;
    }
    const uint8_t *en = b + DX_ROOT_ENTRIES;
    if (!dx_entries(c, en, FSCHECK_DX_MAX, 0))
        return;
    c->in.dx_levels = info[6];
    c->in.dx_count = le16(en + 2);
    for (uint32_t i = 0; i < c->in.dx_count; i++) {
        c->dx_nodes[i] = le32(en + 8 * i + 4);
        c->dx_hashes[i] = i ? le32(en + 8 * i) : 0;
    }
}

// A leaf of an index of one level, whose entries directory_block() found whole: the index looks for
// a name in the last block whose hash isn't past the name's, and goes on to the next while that
// one's hash is the same with its low bit set. One name of those elsewhere is said, and how many.
static void dx_leaf(fscheck_t *c, const uint8_t *b, uint64_t lblk) {
    uint32_t at_index = 0, wrong = 0;
    while (at_index < c->in.dx_count && c->dx_nodes[at_index] != lblk)
        at_index++;
    const bool there = at_index < c->in.dx_count;
    const uint32_t low = there ? c->dx_hashes[at_index] & ~1u : 0;
    const bool last = at_index + 1 >= c->in.dx_count;
    const uint32_t next = last ? 0 : c->dx_hashes[at_index + 1];
    char s[NAME_SHOWN + 4] = "";
    for (uint32_t at = 0; at < BLOCK; at += le16(b + at + DE_REC_LEN)) {
        const uint8_t *e = b + at;
        uint32_t hash = 0;
        if (le32(e) == 0 || e[DE_NAME_LEN] == 0 ||
            !ext4_format_name_hash(e + DE_NAME, e[DE_NAME_LEN], c->hash_seed, c->in.dx_version,
                                   c->hash_unsigned, &hash))
            continue;
        if (there && hash >= low && (last || hash < next))
            continue;                           // next's low bit lets its own hash in
        if (!wrong++)
            shown(s, e + DE_NAME, e[DE_NAME_LEN]);
    }
    if (wrong)
        problem(c, "directory %u: names in block %llu aren't found (%u, '%s' first): its index looks "
                   "elsewhere", (unsigned)c->in.ino, (unsigned long long)lblk, (unsigned)wrong, s);
}

static void entry(fscheck_t *c, uint64_t lblk, uint32_t at, const uint8_t *e) {
    uint32_t ino = le32(e), len = e[DE_NAME_LEN];
    const uint8_t *name = e + DE_NAME;
    char s[NAME_SHOWN + 4];
    bool dot = len == 1 && name[0] == '.', dotdot = len == 2 && name[0] == '.' && name[1] == '.';
    bool first = lblk == 0 && at == 0, second = lblk == 0 && at != 0 && at == le16(c->buf->dir + 4);
    if (first || second) {
        // Said by directory_block(), which also asks for the two when a block ends early.
        if (first ? !dot : !dotdot)
            return;
        if (first && ino != c->in.ino) {
            problem(c, "directory %u: its '.' names inode %u", (unsigned)c->in.ino, (unsigned)ino);
            return;
        }
        if (second && c->in.ino == ROOT_INO && ino != ROOT_INO)
            problem(c, "the root directory's '..' names inode %u", (unsigned)ino);
    } else {
        if (ino == 0)
            return;                             // unused room
        if (dot || dotdot) {
            problem(c, "directory %u: a second '%s'", (unsigned)c->in.ino, dot ? "." : "..");
            return;
        }
        if (len == 0) {
            problem(c, "directory %u: an entry with no name (inode %u)", (unsigned)c->in.ino,
                    (unsigned)ino);
            return;
        }
        if (memchr(name, '/', len) || memchr(name, 0, len))
            problem(c, "directory %u: '%s' has a '/' or a zero in its name", (unsigned)c->in.ino,
                    shown(s, name, len));
    }
    if (ino == 0 || ino > c->inodes_total || (ino < c->first_ino && ino != ROOT_INO)) {
        problem(c, "directory %u: '%s' names inode %u, which no file can have",
                (unsigned)c->in.ino, shown(s, name, len), (unsigned)ino);
        return;
    }
    uint16_t mode = 0;
    switch (named_inode(c, ino, &mode)) {
    case NAMED_UNKNOWN:
        doubt(c, FSCHECK_UNSURE_NAMES);
        return;
    case NAMED_FREE:
        // The bitmap or the name is wrong: an inode in use, passed over, may hold blocks and names.
        doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
        if (ino == ROOT_INO)
            return;                             // said once, by its group
        problem(c, "directory %u: '%s' names inode %u, which is free", (unsigned)c->in.ino,
                shown(s, name, len), (unsigned)ino);
        return;
    case NAMED_OK:
        break;
    }
    named(c, ino, (mode & MODE_TYPE) == MODE_DIR, first, second);
    if (e[DE_TYPE] == 2 && (mode & MODE_TYPE) != MODE_DIR)
        doubt(c, FSCHECK_UNSURE_NAMES);         // a directory, maybe, whose names weren't read
    // A mode that is no type at all is the inode's own problem, said there.
    // Type 0 is ext4's "unknown", which e2fsck passes; lwext4 takes it for a file, right or not.
    if (e[DE_TYPE] == 0 && type_of(mode) > 1)
        problem(c, "directory %u: '%s' has no type, and its inode %u type %u: SOS takes it for a "
                   "file", (unsigned)c->in.ino, shown(s, name, len), (unsigned)ino, type_of(mode));
    else if (e[DE_TYPE] && type_of(mode) && e[DE_TYPE] != type_of(mode))
        problem(c, "directory %u: '%s' has type %u, its inode %u type %u", (unsigned)c->in.ino,
                shown(s, name, len), (unsigned)e[DE_TYPE], (unsigned)ino, type_of(mode));
}

static void directory_block(fscheck_t *c, uint64_t lblk, uint64_t block, bool indexed) {
    uint8_t *b = c->buf->dir;
    if (!read_block(c, block, b, "a directory's")) {
        doubt(c, FSCHECK_UNSURE_NAMES);
        return;
    }
    uint32_t n = 0;
    bool dots = true;
    for (uint32_t at = 0; at < BLOCK; n++) {
        const uint8_t *e = b + at;
        // 12 bytes is the least an entry takes; a length so checked keeps every field inside.
        uint32_t rec = BLOCK - at >= 12 ? le16(e + DE_REC_LEN) : 0;
        if (rec < 12 || rec % 4 || rec > BLOCK - at || DE_NAME + (uint32_t)e[DE_NAME_LEN] > rec) {
            problem(c, "directory %u: block %llu is damaged at byte %u", (unsigned)c->in.ino,
                    (unsigned long long)lblk, (unsigned)at);
            doubt(c, FSCHECK_UNSURE_NAMES);
            return;
        }
        if (lblk == 0 && n < 2 && (e[DE_NAME_LEN] != n + 1 || memcmp(e + DE_NAME, "..", n + 1)))
            dots = false;
        entry(c, lblk, at, e);
        at += rec;
        if (!going(c))
            return;
    }
    if (lblk == 0 && (!dots || n < 2)) {
        problem(c, "directory %u: it doesn't start with '.' and '..'", (unsigned)c->in.ino);
        doubt(c, FSCHECK_UNSURE_NAMES);
        return;
    }
    if (!indexed)
        return;
    if (lblk == 0) {
        dx_root(c, b);
        return;
    }
    if (!c->in.dx_levels && c->in.dx_count && !c->naming) {
        dx_leaf(c, b, lblk);
        return;
    }
    for (uint32_t i = 0; c->in.dx_levels && i < c->in.dx_count; i++)
        if (c->dx_nodes[i] == lblk) {
            // An index node looks like one unused entry over the whole block.
            if (le32(b) != 0 || le16(b + DE_REC_LEN) != BLOCK)
                problem(c, "directory %u: its index block %llu is damaged", (unsigned)c->in.ino,
                        (unsigned long long)lblk);
            else
                dx_entries(c, b + DX_NODE_ENTRIES, DX_NODE_MAX, lblk);
            return;
        }
}

// --- an inode's blocks -------------------------------------------------------------------------

// `len` blocks from `block` belong to the inode: data from logical block `lblk`, or its tree's own
// (`data` false). False ends the walk.
static bool claim(fscheck_t *c, uint64_t lblk, uint64_t block, uint64_t len, bool data,
                  bool written) {
    if (block == 0 || block >= c->blocks || len > c->blocks - block) {
        problem(c, "inode %u: blocks %llu to %llu are outside the volume", (unsigned)c->in.ino,
                (unsigned long long)block, (unsigned long long)(block + len - 1));
        return false;
    }
    // More than the volume has: a damaged tree that goes round, or shares blocks with itself.
    c->in.claimed += len;
    if (c->in.claimed > c->blocks) {
        problem(c, "inode %u: more blocks than the volume has", (unsigned)c->in.ino);
        return false;
    }
    if (hits_structures(c, block, len)) {
        problem(c, "inode %u: blocks %llu to %llu lie over a group's own structures",
                (unsigned)c->in.ino, (unsigned long long)block,
                (unsigned long long)(block + len - 1));
        return false;
    }
    if (c->full)
        hold(c, (uint32_t)block, (uint32_t)len);
    if (!data)
        return true;
    if (c->in.dir) {
        if (lblk != c->in.next || !written) {
            problem(c, "directory %u: it has no block %llu", (unsigned)c->in.ino,
                    (unsigned long long)c->in.next);
            return false;
        }
        if (lblk + len > c->in.dir_blocks) {
            problem(c, "directory %u: it has more blocks than its size, %llu",
                    (unsigned)c->in.ino, (unsigned long long)c->in.dir_blocks);
            return false;
        }
    }
    c->in.next = lblk + len;
    if (written)
        c->in.written = lblk + len;
    return going(c);
}

static bool data_run(fscheck_t *c, uint64_t lblk, uint64_t block, uint64_t len, bool written,
                     bool indexed) {
    if (!claim(c, lblk, block, len, true, written))
        return false;
    for (uint64_t i = 0; c->in.dir && !c->naming && i < len; i++) {
        directory_block(c, lblk + i, block + i, indexed);
        if (!going(c))
            return false;
    }
    return true;
}

static bool bad_tree(fscheck_t *c, const char *what) {
    problem(c, "inode %u: its extent tree is damaged: %s", (unsigned)c->in.ino, what);
    return false;
}

// One node of an extent tree: `node` is the root in the inode (block 0) or buf->tree, which holds
// `block` and is read again after each child has used it. Everything under it lies in the logical
// blocks [lo, hi), which are disjoint between siblings: no node is visited twice.
static bool extent_node(fscheck_t *c, const uint8_t *node, uint64_t block, uint32_t room,
                        uint32_t depth, uint64_t lo, uint64_t hi, bool indexed) {
    uint32_t entries = le16(node + EH_ENTRIES), max = le16(node + EH_MAX);
    if (le16(node) != EH_MAGIC)
        return bad_tree(c, "no header");
    if (le16(node + EH_DEPTH) != depth)
        return bad_tree(c, "a node of the wrong depth");
    if (max == 0 || max > room || entries > max)
        return bad_tree(c, "too many entries");
    if (entries == 0)
        return !block && !depth ? true : bad_tree(c, "an empty node");
    uint64_t from = lo;
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *e = node + EE_SIZE * (i + 1);
        uint64_t lblk = le32(e);
        if (lblk < from || lblk >= hi)
            return bad_tree(c, "entries out of order");
        if (depth == 0) {
            uint32_t len = le16(e + EE_LEN);
            bool written = len <= EE_INIT_MAX_LEN;
            if (!written)
                len -= EE_INIT_MAX_LEN;
            uint64_t start = le32(e + EE_START_LO) | (uint64_t)le16(e + EE_START_HI) << 32;
            if (len == 0 || len > hi - lblk)
                return bad_tree(c, "an extent of a wrong length");
            if (!data_run(c, lblk, start, len, written, indexed))
                return false;
            from = lblk + len;
            continue;
        }
        uint64_t child = le32(e + EI_LEAF_LO) | (uint64_t)le16(e + EI_LEAF_HI) << 32;
        uint64_t end = i + 1 < entries ? le32(e + EE_SIZE) : hi;
        if (end <= lblk || end > hi)
            return bad_tree(c, "entries out of order");
        if (!claim(c, 0, child, 1, false, true) ||
            !read_block(c, child, c->buf->tree, "an extent tree's"))
            return false;
        if (!extent_node(c, c->buf->tree, child, (BLOCK - EE_SIZE) / EE_SIZE, depth - 1, lblk, end,
                         indexed))
            return false;
        if (block && i + 1 < entries && !read_block(c, block, c->buf->tree, "an extent tree's"))
            return false;
        from = end;
    }
    return true;
}

// A block of pointers: `level` 0 points to data. As the extents, read again after each child. The
// journal is mapped so (lwext4's format makes it), and a file may be on a card from a computer.
static bool pointer_block(fscheck_t *c, uint64_t block, unsigned level, uint64_t lblk,
                          bool indexed) {
    if (!claim(c, 0, block, 1, false, true) ||
        !read_block(c, block, c->buf->tree, "a block of pointers"))
        return false;
    uint64_t each = 1;
    for (unsigned i = 0; i < level; i++)
        each *= BLOCK / 4;
    for (uint32_t i = 0; i < BLOCK / 4; i++) {
        uint32_t to = le32(c->buf->tree + 4 * i);
        if (!to)
            continue;                           // a hole
        if (level == 0) {
            if (!data_run(c, lblk + i, to, 1, true, indexed))
                return false;
            continue;
        }
        if (!pointer_block(c, to, level - 1, lblk + i * each, indexed) ||
            !read_block(c, block, c->buf->tree, "a block of pointers"))
            return false;
    }
    return true;
}

static bool block_map(fscheck_t *c, const uint8_t *ib, bool indexed) {
    for (uint32_t i = 0; i < 12; i++) {
        uint32_t to = le32(ib + 4 * i);
        if (to && !data_run(c, i, to, 1, true, indexed))
            return false;
    }
    uint64_t lblk = 12, each = BLOCK / 4;
    for (unsigned level = 0; level < 3; level++) {
        uint32_t to = le32(ib + 4 * (12 + level));
        if (to && !pointer_block(c, to, level, lblk, indexed))
            return false;
        lblk += each;
        each *= BLOCK / 4;
    }
    return true;
}

// --- inodes ------------------------------------------------------------------------------------

// False: damage hides some of its blocks, or a directory's names.
static bool inode_check(fscheck_t *c, uint32_t ino, const uint8_t *raw) {
    uint8_t in[I_BLOCKS_HI + 2];                // its block of the table may be read over below
    memcpy(in, raw, sizeof in);
    uint16_t mode = le16(in + I_MODE), links = le16(in + I_LINKS), type = mode & MODE_TYPE;
    uint32_t flags = le32(in + I_FLAGS);
    uint64_t size = le32(in + I_SIZE_LO) | (uint64_t)le32(in + I_SIZE_HI) << 32;
    uint64_t sectors = le32(in + I_BLOCKS_LO) | (uint64_t)le16(in + I_BLOCKS_HI) << 32;
    memset(&c->in, 0, sizeof c->in);
    c->in.ino = ino;
    if (ino < c->first_ino && ino != ROOT_INO && ino != JOURNAL_INO)
        return sectors == 0;                    // ext4's own, and unused here (e2fsck -c's list of
                                                // bad blocks has some)
    c->inodes_used++;
    c->in.dir = type == MODE_DIR;
    c->directories += c->in.dir;
    if (c->full && !c->naming && ino != JOURNAL_INO) {      // which no directory names
        c->links[ino - 1] = (uint16_t)(c->links[ino - 1] - links);
        if (c->in.dir && !(c->unsure & FSCHECK_UNSURE_NAMES))
            dir_slot(c, ino, true);
    }
    if (!type_of(mode)) {
        problem(c, "inode %u: in use, with mode %06o, which is no kind of file", (unsigned)ino,
                (unsigned)mode);
        doubt(c, FSCHECK_UNSURE_NAMES);         // it may have been a directory
        return false;
    }
    if (ino == ROOT_INO && !c->in.dir) {
        problem(c, "the root directory (inode 2) is not a directory");
        doubt(c, FSCHECK_UNSURE_NAMES);
        return false;
    }
    if (links == 0)
        problem(c, "inode %u: in use, with no links", (unsigned)ino);
    if (le32(in + I_FILE_ACL) != 0)
        problem(c, "inode %u: it names a block of extended attributes, which the volume hasn't",
                (unsigned)ino);
    bool has_blocks = type == MODE_FILE || type == MODE_DIR || (type == MODE_LINK && sectors != 0);
    if (!has_blocks) {
        // A device, a pipe, a socket, or a link whose target is in the inode itself.
        if (sectors != 0)
            problem(c, "inode %u: %llu sectors, and its kind of file has none", (unsigned)ino,
                    (unsigned long long)sectors);
        if (type == MODE_LINK && (size == 0 || size >= I_BLOCK_SIZE))
            problem(c, "inode %u: a link of %llu bytes with no block", (unsigned)ino,
                    (unsigned long long)size);
        return sectors == 0;
    }
    if (c->in.dir) {
        c->in.dir_blocks = size / BLOCK;
        if (size == 0 || size % BLOCK || c->in.dir_blocks > DIR_BLOCKS_MAX) {
            problem(c, "directory %u: a size of %llu bytes", (unsigned)ino,
                    (unsigned long long)size);
            return false;
        }
    }
    bool indexed = c->in.dir && (flags & I_FLAG_INDEX), whole;
    const uint8_t *ib = in + I_BLOCK;
    if (flags & I_FLAG_EXTENTS) {
        uint32_t depth = le16(ib + EH_DEPTH);
        if (le16(ib) == EH_MAGIC && depth > EXTENT_DEPTH_MAX)
            whole = bad_tree(c, "too deep");
        else
            whole = extent_node(c, ib, 0, (I_BLOCK_SIZE - EE_SIZE) / EE_SIZE, depth, 0, LBLOCK_END,
                                indexed);
    } else {
        whole = block_map(c, ib, indexed);
    }
    if (!whole)
        return false;                           // said, or stopped; its totals mean nothing
    uint64_t held = c->in.claimed * SPB;
    if (held != sectors)
        problem(c, "inode %u: %llu sectors in its blocks, %llu by its count", (unsigned)ino,
                (unsigned long long)held, (unsigned long long)sectors);
    if (c->in.dir && c->in.next != c->in.dir_blocks) {
        problem(c, "directory %u: it has no block %llu", (unsigned)ino,
                (unsigned long long)c->in.next);
        return false;
    }
    if (!c->in.dir && c->in.written > size / BLOCK + (size % BLOCK != 0))
        problem(c, "inode %u: %llu bytes, with data up to block %llu", (unsigned)ino,
                (unsigned long long)size, (unsigned long long)(c->in.written - 1));
    if (!c->in.dir && size > (flags & I_FLAG_EXTENTS ? LBLOCK_END - 1 : MAP_BLOCKS) * BLOCK)
        problem(c, "inode %u: a size of %llu bytes, more than a file can have", (unsigned)ino,
                (unsigned long long)size);
    return le32(in + I_FILE_ACL) == 0;          // (its block of attributes isn't followed)
}

static void inode(fscheck_t *c, uint32_t ino, const uint8_t *raw) {
    if (!inode_check(c, ino, raw))
        doubt(c, FSCHECK_UNSURE_BLOCKS | (c->in.dir ? FSCHECK_UNSURE_NAMES : 0));
}

static void group_table(fscheck_t *c, uint32_t g, const group_t *gr) {
    uint32_t dirs = 0;
    bool all = true;
    for (uint32_t b = 0; b < c->table_blocks; b++) {
        // The table's blocks with no inode in use aren't read: most of a new card's.
        const uint8_t *bits = c->buf->inodes + b * INODES_PER_BLOCK / 8;
        _Static_assert(INODES_PER_BLOCK == 16, "two bytes of the bitmap a block");
        if (!bits[0] && !bits[1])
            continue;
        if (!read_block(c, (uint64_t)gr->inode_table + b, c->buf->table, "an inode table's")) {
            all = false;
            doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
            if (!going(c))
                return;
            continue;
        }
        for (uint32_t i = 0; i < INODES_PER_BLOCK; i++) {
            if (!bit_set(bits, i))
                continue;
            uint32_t before = c->directories;
            inode(c, g * c->inodes_per_group + b * INODES_PER_BLOCK + i + 1,
                  c->buf->table + i * INODE_SIZE);
            dirs += c->directories - before;
            if (!going(c))
                return;
        }
    }
    if (all && dirs != gr->used_dirs)
        problem(c, "group %u: %u directories, %u by its descriptor", (unsigned)g, (unsigned)dirs,
                (unsigned)gr->used_dirs);
}

// --- the volume --------------------------------------------------------------------------------

static fscheck_result_t start(fscheck_t *c, uint8_t sb[SB_SIZE]) {
    c->why[0] = '\0';
    c->unclean = c->error_flag = false;
    c->problems = c->listed = c->bad_reads = c->nfailed = 0;
    c->groups = c->inodes_total = c->inodes_expected = c->inodes_used = c->directories = 0;
    c->blocks = 0;
    c->end = FSCHECK_DONE;
    c->full = c->naming = false;
    c->unsure = 0;
    c->nshared = c->shared_more = 0;
    c->at_desc = c->at_named = c->at_bitmap = c->at_claimed = NOWHERE;
    c->part_start = 0;
    c->part_sectors = c->volume_sectors;
    if (!read_sectors(c, 0, 1, c->buf->desc))
        return refuse(c, "the volume's first sector can't be read");
    uint64_t first, count;
    ext4_part_find(c->buf->desc, c->volume_sectors, &first, &count);
    if (first > c->volume_sectors || count > c->volume_sectors - first)
        return refuse(c, "no partition to check");
    c->part_start = first;
    c->part_sectors = count;

    ext4_shape_want_t want = ext4_format_want(&ext4_format_default, count * FSCHECK_SECTOR);
    ext4_shape_info_t info;
    char why[120];
    ext4_shape_t shape = ext4_shape_check_info(&want, shape_read, c, why, sizeof why, &info);
    if (shape == EXT4_SHAPE_IO)
        return refuse(c, "the volume can't be read: %s", why);
    if (shape != EXT4_SHAPE_OK)
        return refuse(c, "not a volume 'sd format' makes: %s", why);
    c->unclean = info.needs_recovery || info.journal_in_use;
    if (c->unclean && !c->force)
        return refuse(c, "its journal has changes to replay");
    if (!shape_read(c, SB_OFF, sb, SB_SIZE))
        return refuse(c, "the superblock can't be read");

    c->error_flag = (le16(sb + SB_STATE) & SB_STATE_ERROR) != 0;
    c->blocks = le32(sb + SB_BLOCKS_COUNT);
    c->inodes_total = le32(sb + SB_INODES_COUNT);
    c->inodes_per_group = le32(sb + SB_INODES_PER_GROUP);
    c->table_blocks = c->inodes_per_group / INODES_PER_BLOCK;
    c->groups = (uint32_t)((c->blocks + BLOCKS_PER_GROUP - 1) / BLOCKS_PER_GROUP);
    c->gdt_blocks = (uint32_t)(((uint64_t)c->groups * BG_SIZE + BLOCK - 1) / BLOCK);
    c->reserved_gdt = le16(sb + SB_RESERVED_GDT);
    c->first_ino = le32(sb + SB_FIRST_INO);
    c->sparse = (le32(sb + SB_FEATURE_RO) & RO_SPARSE_SUPER) != 0;
    memcpy(c->hash_seed, sb + SB_HASH_SEED, sizeof c->hash_seed);
    c->hash_unsigned = (le32(sb + SB_FLAGS) & SB_FLAG_UNSIGNED_HASH) != 0;
    uint32_t free = le32(sb + SB_FREE_INODES);
    c->inodes_expected = free < c->inodes_total ? c->inodes_total - free : 0;
    // The shape check has fixed these; the arithmetic here rests on them, so they are asked again.
    if (c->blocks == 0 || c->blocks > count / SPB || c->inodes_per_group == 0 ||
        c->inodes_per_group > 8 * BLOCK || c->inodes_per_group % INODES_PER_BLOCK ||
        c->inodes_total / c->inodes_per_group != c->groups)
        return refuse(c, "block groups unlike SOS's");
    return FSCHECK_DONE;
}

// The groups, and every inode in use with what hangs from it. In the naming walk only the inodes'
// blocks count.
static void walk(fscheck_t *c) {
    for (uint32_t g = 0; g < c->groups && going(c); g++) {
        group_t gr;
        if (!group_get(c, g, &gr)) {            // its descriptor can't be read: said
            doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
            continue;
        }
        if (!gr.placed) {
            problem(c, "group %u: its descriptor puts its bitmaps or inode table in a wrong place; "
                       "its inodes aren't checked", (unsigned)g);
            doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
            continue;
        }
        if (!c->naming)
            group_blocks(c, g, &gr);
        if (group_inodes(c, g, &gr))
            group_table(c, g, &gr);
        else
            doubt(c, FSCHECK_UNSURE_BLOCKS | FSCHECK_UNSURE_NAMES);
    }
}

// --- the full check ----------------------------------------------------------------------------

// Blocks two inodes hold (or one inode twice).
static void full_shared(fscheck_t *c) {
    if (!c->nshared)
        return;
    uint32_t used = c->inodes_used, dirs = c->directories;
    c->naming = true;
    walk(c);
    c->naming = false;
    c->inodes_used = used;
    c->directories = dirs;
    // Said after a stop too, or a card that went: without the first holder where it wasn't reached.
    for (uint32_t i = 0; i < c->nshared; i++) {
        char first[32] = "";
        if (c->shared[i].first)
            snprintf(first, sizeof first, ", the first by inode %u", (unsigned)c->shared[i].first);
        problem(c, "inode %u: %u of its blocks from %u on are held already%s",
                (unsigned)c->shared[i].second, (unsigned)c->shared[i].len,
                (unsigned)c->shared[i].start, first);
    }
    if (c->shared_more)
        problem(c, "%u more blocks are held twice", (unsigned)c->shared_more);
}

// Blocks in use by the bitmaps that nothing holds.
static void full_lost(fscheck_t *c) {
    c->at_bitmap = NOWHERE;
    for (uint32_t g = 0; g < c->groups && going(c); g++) {
        group_t gr;
        if (!group_get(c, g, &gr) || !read_block(c, gr.block_bitmap, c->buf->bitmap,
                                                 "a block bitmap"))
            continue;
        uint32_t lost = 0, first = 0;
        for (uint32_t i = gr.prefix; i < gr.blocks; i++) {
            uint32_t b = (uint32_t)gr.first + i;
            if (!bit_set(c->buf->bitmap, i) || bit_set(c->held, b) || b == gr.block_bitmap ||
                b == gr.inode_bitmap || in_table(c, b, gr.inode_table))
                continue;
            if (lost++ == 0)
                first = b;
        }
        if (lost)
            problem(c, "group %u: %u blocks in use by its bitmap that nothing holds, from block %u",
                    (unsigned)g, (unsigned)lost, (unsigned)first);
    }
}

// Directories that a walk up from name to name doesn't bring to the root. Each is passed once.
static void full_connected(fscheck_t *c) {
    for (uint32_t i = 0; i < c->dir_slots; i++) {
        fscheck_dir_t *d = &c->dirs[i];
        if (i % 4096 == 0 && !going(c))
            return;
        if (d->ino == 0 || d->ino == ROOT_INO)
            continue;
        if (!d->named_by)
            problem(c, "directory %u: no directory names it: it is cut off from the root",
                    (unsigned)d->ino);
        else if (d->dotdot && d->dotdot != d->named_by)
            problem(c, "directory %u: its '..' is directory %u, and directory %u names it",
                    (unsigned)d->ino, (unsigned)d->dotdot, (unsigned)d->named_by);
        while (d && d->ino != ROOT_INO && !d->walk) {
            d->walk = i + 1;
            d = d->named_by ? dir_slot(c, d->named_by, false) : NULL;
            if (d && d->walk == i + 1)
                problem(c, "directory %u: it is below itself, in a loop cut off from the root",
                        (unsigned)d->ino);
        }
    }
}

// Each inode's link count against the names found for it.
static void full_links(fscheck_t *c) {
    for (uint32_t ino = 1; ino <= c->inodes_total; ino++) {
        if (ino % 4096 == 0 && !going(c))
            return;
        const uint16_t off = c->links[ino - 1];
        if (!off)
            continue;
        const fscheck_dir_t *d = dir_slot(c, ino, false);
        if (d && ino != ROOT_INO && !d->named_by && off == 0xFFFFu)
            continue;                           // only the name it lacks, said already
        if (c->listed >= FSCHECK_LINES_MAX) {
            c->problems++;                      // not worth a read each
            continue;
        }
        group_t gr;
        uint32_t i = (ino - 1) % c->inodes_per_group;
        if (!group_get(c, (ino - 1) / c->inodes_per_group, &gr) ||
            !keep_block(c, (uint64_t)gr.inode_table + i / INODES_PER_BLOCK, c->buf->named,
                        &c->at_named, "an inode table's")) {
            if (!going(c))
                return;
            continue;
        }
        uint16_t links = le16(c->buf->named + i % INODES_PER_BLOCK * INODE_SIZE + I_LINKS);
        uint16_t names = (uint16_t)(links + off);
        if (!links)
            continue;                           // said when it was checked
        if (!names)
            problem(c, "inode %u: in use, and no directory names it", (unsigned)ino);
        else
            problem(c, "inode %u: a link count of %u, and %u names found", (unsigned)ino,
                    (unsigned)links, (unsigned)names);
    }
}

// The tables' room without the directories'; start() has read the volume's sizes.
static size_t tables_fixed(const fscheck_t *c) {
    return (size_t)((c->blocks + 7) / 8 + 3) / 4 * 4 + ((size_t)c->inodes_total * 2 + 3) / 4 * 4;
}

#define DIR_SLOTS_SPARE 64u

size_t fscheck_tables_bytes(fscheck_t *c) {
    uint8_t sb[SB_SIZE];
    fscheck_result_t r = start(c, sb);
    c->at_desc = NOWHERE;
    c->naming = true;                           // silent: the check itself will say what is wrong
    uint64_t dirs = 0;
    for (uint32_t g = 0; r == FSCHECK_DONE && g < c->groups && going(c); g++) {
        group_t gr;
        if (!group_get(c, g, &gr))
            continue;
        dirs += gr.used_dirs < c->inodes_per_group ? gr.used_dirs : c->inodes_per_group;
    }
    c->naming = false;
    if (r != FSCHECK_DONE || c->end != FSCHECK_DONE)
        return 0;
    // Half as many slots again, so that a look-up ends soon.
    uint64_t bytes = tables_fixed(c) + (dirs + dirs / 2 + DIR_SLOTS_SPARE) * sizeof(fscheck_dir_t);
    return bytes < SIZE_MAX / 2 ? (size_t)bytes : SIZE_MAX / 2;
}

static void tables_set(fscheck_t *c) {
    size_t fixed = tables_fixed(c);
    if (!c->tables || c->tables_len < fixed + sizeof(fscheck_dir_t))
        return;
    size_t slots = (c->tables_len - fixed) / sizeof(fscheck_dir_t);
    c->dirs = c->tables;
    c->dir_slots = slots < c->inodes_total ? (uint32_t)slots : c->inodes_total;
    c->links = (uint16_t *)(void *)(c->dirs + c->dir_slots);
    c->held = (uint8_t *)c->links + ((size_t)c->inodes_total * 2 + 3) / 4 * 4;
    memset(c->tables, 0, fixed + c->dir_slots * sizeof(fscheck_dir_t));
    c->full = true;
}

fscheck_result_t fscheck_run(fscheck_t *c) {
    uint8_t sb[SB_SIZE];
    fscheck_result_t r = start(c, sb);
    if (c->end == FSCHECK_STOPPED)
        return FSCHECK_STOPPED;
    if (r != FSCHECK_DONE)
        return r;
    c->at_desc = NOWHERE;                       // the shape check read through its buffer
    tables_set(c);
    walk(c);
    if (c->full)
        full_shared(c);
    if (c->full && !(c->unsure & FSCHECK_UNSURE_BLOCKS) && going(c))
        full_lost(c);
    if (c->full && !(c->unsure & FSCHECK_UNSURE_NAMES) && going(c)) {
        full_connected(c);
        full_links(c);
    }
    return c->end;
}
