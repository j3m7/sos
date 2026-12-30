// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd trim`'s reading and erasing (trim.h). On-disk offsets are the kernel's
// Documentation/filesystems/ext4/; the volume's shape (4 KB blocks, no flex_bg, meta_bg, 64bit
// or resize_inode, 32-byte descriptors) is what fs/ext4_shape.c has already accepted.

#include "files/trim.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"

#define SB_OFF                  1024u
#define SB_SIZE                 256u
#define SB_BLOCKS_COUNT         0x04
#define SB_FIRST_DATA_BLOCK     0x14
#define SB_BLOCKS_PER_GROUP     0x20
#define SB_INODES_PER_GROUP     0x28
#define SB_STATE                0x3A
#define SB_FEATURE_RO           0x64
#define SB_RESERVED_GDT         0xCE
#define SB_STATE_ERROR          0x0002u
#define RO_SPARSE_SUPER         0x0001u

#define BG_BLOCK_BITMAP         0x00
#define BG_INODE_BITMAP         0x04
#define BG_INODE_TABLE          0x08
#define BG_FREE_BLOCKS          0x0C
#define BG_FLAGS                0x12
#define BG_BLOCK_UNINIT         0x0002u
#define BG_SIZE                 32u
#define INODE_SIZE              256u

#define SPB (TRIM_BLOCK / TRIM_SECTOR)          // sectors a block

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (unsigned)p[1] << 8);
}

__attribute__((format(printf, 2, 3)))
static trim_result_t refuse(trim_t *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t->why, sizeof t->why, fmt, ap);
    va_end(ap);
    return TRIM_REFUSED;
}

static bool stopped(trim_t *t) {
    return t->stop && t->stop(t->ctx);
}

static void say(trim_t *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(trim_t *t, const char *fmt, ...) {
    if (!t->line)
        return;
    char text[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    t->line(t->ctx, text);
}

// `n` sectors of the volume into t->buf (the bitmap's block).
static bool read_sectors(trim_t *t, uint64_t lba, uint32_t n, uint8_t *dst) {
    if (t->beat)
        t->beat(t->ctx);
    return lba <= t->volume_sectors && n <= t->volume_sectors - lba &&
           t->read(t->ctx, lba, n, dst);
}

// `len` bytes at byte `off` of the partition, through the buffer's sector.
static bool read_part(trim_t *t, uint64_t off, void *out, size_t len) {
    uint8_t *sec = t->buf + TRIM_BLOCK;
    uint8_t *dst = out;
    while (len) {
        uint64_t lba = t->part_start + off / TRIM_SECTOR;
        size_t at = (size_t)(off % TRIM_SECTOR), n = TRIM_SECTOR - at < len ? TRIM_SECTOR - at : len;
        if (off / TRIM_SECTOR >= t->part_sectors || !read_sectors(t, lba, 1, sec))
            return false;
        memcpy(dst, sec + at, n);
        dst += n;
        off += n;
        len -= n;
    }
    return true;
}

static bool shape_read(void *ctx, uint64_t off, void *buf, size_t len) {
    return read_part(ctx, off, buf, len);
}

static bool bit_set(const uint8_t *bm, uint32_t i) {
    return ((unsigned)bm[i >> 3] >> (i & 7)) & 1u;
}

// --- the check ---------------------------------------------------------------------------------

trim_result_t trim_check(trim_t *t) {
    t->why[0] = '\0';
    t->part_start = 0;
    t->part_sectors = t->volume_sectors;
    uint8_t *sec = t->buf + TRIM_BLOCK;
    if (!read_sectors(t, 0, 1, sec)) {
        snprintf(t->why, sizeof t->why, "the volume's first sector can't be read");
        return TRIM_FAILED;
    }
    ext4_part_find(sec, t->volume_sectors, &t->part_start, &t->part_sectors);
    if (t->part_sectors < SPB * 16 || t->part_start > t->volume_sectors ||
        t->part_sectors > t->volume_sectors - t->part_start)
        return refuse(t, "no partition to trim");

    ext4_shape_want_t want = ext4_format_want(&ext4_format_default, t->part_sectors * TRIM_SECTOR);
    ext4_shape_info_t info;
    char why[120];
    ext4_shape_t shape = ext4_shape_check_info(&want, shape_read, t, why, sizeof why, &info);
    if (shape == EXT4_SHAPE_IO) {
        snprintf(t->why, sizeof t->why, "the volume can't be read: %s", why);
        return TRIM_FAILED;
    }
    if (shape != EXT4_SHAPE_OK)
        return refuse(t, "not a volume 'sd format' makes: %s", why);
    if (info.needs_recovery || info.journal_in_use)
        return refuse(t, "the volume wasn't unmounted cleanly (its journal isn't empty): 'sd mount' "
                         "it once, 'sd unmount' it, then 'sd trim'");

    uint8_t sb[SB_SIZE];
    if (!read_part(t, SB_OFF, sb, sizeof sb)) {
        snprintf(t->why, sizeof t->why, "the superblock can't be read");
        return TRIM_FAILED;
    }
    if (le16(sb + SB_STATE) & SB_STATE_ERROR)
        return refuse(t, "the volume's error flag is set: check it first ('sd check', or e2fsck "
                         "on a computer)");
    t->blocks = le32(sb + SB_BLOCKS_COUNT);
    t->blocks_per_group = le32(sb + SB_BLOCKS_PER_GROUP);
    uint32_t first = le32(sb + SB_FIRST_DATA_BLOCK);
    // The shape check has fixed these; a trim depends on them, so they are asked again.
    if (first != 0 || t->blocks_per_group != 8 * TRIM_BLOCK || t->blocks == 0 ||
        t->blocks > t->part_sectors / SPB)
        return refuse(t, "block groups unlike SOS's");
    t->groups = (uint32_t)((t->blocks + t->blocks_per_group - 1) / t->blocks_per_group);
    return TRIM_OK;
}

// --- the passes --------------------------------------------------------------------------------

static uint64_t mb(uint64_t sectors) {
    return sectors * TRIM_SECTOR >> 20;
}

// The part of the volume sectors [first, first + n) the erase unit lets through: inside the
// card's own unit boundaries (the card's sector is the volume's plus its offset). *a_n is 0 for
// a run no unit fits in.
void trim_inward(const trim_t *t, uint64_t first, uint64_t n, uint64_t *a_first, uint64_t *a_n) {
    uint64_t al = t->align > 1 ? t->align : 1;
    uint64_t cs = (uint64_t)t->card_offset + first, ce = cs + n;
    uint64_t as = (cs + al - 1) / al * al, ae = ce / al * al;
    *a_first = 0;
    *a_n = 0;
    if (ae > as) {
        *a_first = as - t->card_offset;
        *a_n = ae - as;
    }
}

static void list_run(trim_t *t, uint64_t first, uint64_t n) {
    if (t->listed >= TRIM_LINES_MAX)
        return;
    t->listed++;
    uint64_t cs = (uint64_t)t->card_offset + first;
    if (n * TRIM_SECTOR >= (1u << 20))
        say(t, "  sectors %llu to %llu (%llu MB)", (unsigned long long)cs,
            (unsigned long long)(cs + n - 1), (unsigned long long)mb(n));
    else
        say(t, "  sectors %llu to %llu (%llu KB)", (unsigned long long)cs,
            (unsigned long long)(cs + n - 1), (unsigned long long)(n / 2));
}

// One free run, whole blocks [blk, blk + len), in the survey or the erase.
static void run_found(trim_t *t, uint64_t blk, uint64_t len) {
    uint64_t first = t->part_start + blk * SPB, n = len * SPB;
    uint64_t a_first, a_n;
    trim_inward(t, first, n, &a_first, &a_n);
    // Before anything else here, the partition's bounds: no run, aligned or not, leaves it.
    if (first < t->part_start || n > t->part_sectors || first - t->part_start > t->part_sectors - n) {
        t->pass_result = TRIM_FAILED;
        return;
    }
    if (!t->erasing) {
        t->runs++;
        t->free_sectors += n;
        t->erasable_sectors += a_n;
        if (a_n > t->best_n) {
            t->best_first = a_first;
            t->best_n = a_n;
        }
        if (n > t->big_n) {
            t->big_first = first;
            t->big_n = n;
        }
        list_run(t, first, n);
        return;
    }
    uint64_t chunk = t->chunk ? t->chunk : 8192, al = t->align > 1 ? t->align : 1;
    chunk = chunk / al * al;
    if (!chunk)
        chunk = al;
    for (uint64_t cur = a_first, end = a_first + a_n; cur < end;) {
        if (stopped(t)) {
            t->next = cur;
            t->pass_result = TRIM_STOPPED;
            return;
        }
        uint64_t c = end - cur < chunk ? end - cur : chunk;
        if (cur < t->part_start || c > t->part_sectors ||
            cur - t->part_start > t->part_sectors - c || c > UINT32_MAX) {
            t->pass_result = TRIM_FAILED;       // never reached by construction
            return;
        }
        if (t->beat)
            t->beat(t->ctx);
        trim_erase_t e = t->erase(t->ctx, cur, (uint32_t)c);
        if (e == TRIM_ERASE_ABORT) {
            t->failed_chunks++;
            t->aborted = true;
            t->next = cur;
            t->pass_result = TRIM_FAILED;
            return;
        }
        if (e == TRIM_ERASE_OK) {
            t->erased_sectors += c;
            t->erased_chunks++;
            t->in_row = 0;
        } else {
            t->failed_chunks++;
            if (++t->in_row >= TRIM_GIVE_UP) {
                t->gave_up = true;
                t->next = cur;
                t->pass_result = TRIM_FAILED;
                return;
            }
        }
        t->done_sectors += c;
        cur += c;
    }
}

static void add_free(trim_t *t, uint64_t blk, uint64_t n) {
    if (t->run_len && t->run_start + t->run_len == blk) {
        t->run_len += n;
        return;
    }
    if (t->run_len)
        run_found(t, t->run_start, t->run_len);
    t->run_start = blk;
    t->run_len = n;
}

// The group's descriptor, its bitmap, and the checks on both; then its free blocks to add_free().
static trim_result_t one_group(trim_t *t, uint32_t g, uint32_t gdt_blocks, uint32_t reserved,
                               uint32_t inodes_per_group, bool sparse) {
    uint8_t d[BG_SIZE];
    if (!read_part(t, (uint64_t)(1 + (uint64_t)g * BG_SIZE / TRIM_BLOCK) * TRIM_BLOCK +
                          (uint64_t)g * BG_SIZE % TRIM_BLOCK, d, sizeof d)) {
        snprintf(t->why, sizeof t->why, "the descriptor of group %u can't be read", (unsigned)g);
        return TRIM_FAILED;
    }
    if (le16(d + BG_FLAGS) & BG_BLOCK_UNINIT) {
        t->uninit_groups++;                     // "never used", which damage says: left alone
        return TRIM_OK;
    }
    uint64_t gb = (uint64_t)g * t->blocks_per_group;
    uint32_t gblocks = (uint32_t)(t->blocks - gb < t->blocks_per_group ? t->blocks - gb
                                                                       : t->blocks_per_group);
    uint32_t bmp = le32(d + BG_BLOCK_BITMAP), ibmp = le32(d + BG_INODE_BITMAP),
             itab = le32(d + BG_INODE_TABLE);
    uint32_t itab_blocks = inodes_per_group * INODE_SIZE / TRIM_BLOCK;
    bool has_sb = g == 0 || !sparse || g == 1;
    for (uint32_t p = 3; !has_sb && p <= 7; p += 2)
        for (uint64_t q = p; q <= g; q *= p)
            if (q == g)
                has_sb = true;
    uint32_t prefix = has_sb ? 1 + gdt_blocks + reserved : 0;
    // Its structures lie inside the group and clear of its superblock copy and descriptors.
    bool where = bmp >= gb + prefix && bmp < gb + gblocks && ibmp >= gb + prefix &&
                 ibmp < gb + gblocks && itab >= gb + prefix && itab + itab_blocks <= gb + gblocks &&
                 itab + itab_blocks > itab;
    if (!where) {
        return refuse(t, "group %u's descriptor puts its bitmaps or inode table outside the group: "
                         "the volume is damaged ('sd check')", (unsigned)g);
    }
    if (t->beat)
        t->beat(t->ctx);
    uint8_t *bm = t->buf;
    if (!read_sectors(t, t->part_start + (uint64_t)bmp * SPB, SPB, bm)) {
        snprintf(t->why, sizeof t->why, "group %u's block bitmap can't be read", (unsigned)g);
        return TRIM_FAILED;
    }
    // The bitmap shows what the group holds of its own as in use, whatever else it says.
    bool ok = true;
    for (uint32_t i = 0; i < prefix && ok; i++)
        ok = bit_set(bm, i);
    ok = ok && bit_set(bm, bmp - (uint32_t)gb) && bit_set(bm, ibmp - (uint32_t)gb);
    for (uint32_t i = 0; i < itab_blocks && ok; i++)
        ok = bit_set(bm, itab - (uint32_t)gb + i);
    if (!ok)
        return refuse(t, "group %u's block bitmap doesn't show its own structures in use: the "
                         "volume is damaged ('sd check')", (unsigned)g);
    uint32_t zeros = 0;
    for (uint32_t i = 0; i < gblocks; i++)
        zeros += !bit_set(bm, i);
    if (zeros != le16(d + BG_FREE_BLOCKS))
        return refuse(t, "group %u's bitmap shows %u free blocks, its descriptor %u: the volume "
                         "is damaged ('sd check')", (unsigned)g, (unsigned)zeros,
                      (unsigned)le16(d + BG_FREE_BLOCKS));
    if (!t->erasing && zeros == 0)
        return TRIM_OK;
    for (uint32_t i = 0; i < gblocks;) {
        uint8_t byte = bm[i >> 3];
        if ((i & 7) == 0 && i + 8 <= gblocks) {
            if (byte == 0xFF) {
                i += 8;
                continue;
            }
            if (byte == 0x00) {
                add_free(t, gb + i, 8);
                i += 8;
            } else {
                for (uint32_t k = 0; k < 8; k++)
                    if (!(((unsigned)byte >> k) & 1u))
                        add_free(t, gb + i + k, 1);
                i += 8;
            }
        } else {
            if (!bit_set(bm, i))
                add_free(t, gb + i, 1);
            i++;
        }
        if (t->pass_result != TRIM_OK)
            return t->pass_result;
    }
    return t->pass_result;
}

static trim_result_t pass(trim_t *t, bool erasing) {
    uint8_t sb[SB_SIZE];
    if (!read_part(t, SB_OFF, sb, sizeof sb)) {
        snprintf(t->why, sizeof t->why, "the superblock can't be read");
        return TRIM_FAILED;
    }
    uint32_t gdt_blocks = (uint32_t)(((uint64_t)t->groups * BG_SIZE + TRIM_BLOCK - 1) / TRIM_BLOCK);
    uint32_t reserved = le16(sb + SB_RESERVED_GDT);
    uint32_t inodes_per_group = le32(sb + SB_INODES_PER_GROUP);
    bool sparse = (le32(sb + SB_FEATURE_RO) & RO_SPARSE_SUPER) != 0;
    if (inodes_per_group == 0 || inodes_per_group > 8 * TRIM_BLOCK ||
        inodes_per_group * INODE_SIZE % TRIM_BLOCK)
        return refuse(t, "inodes per group unlike SOS's");
    t->erasing = erasing;
    t->pass_result = TRIM_OK;
    t->run_start = t->run_len = 0;
    t->uninit_groups = 0;
    if (erasing) {
        t->done_sectors = t->erased_sectors = 0;
        t->erased_chunks = t->failed_chunks = 0;
        t->in_row = 0;
        t->gave_up = t->aborted = false;
    } else {
        t->free_sectors = t->erasable_sectors = 0;
        t->runs = t->listed = 0;
        t->best_first = t->best_n = t->big_first = t->big_n = 0;
    }
    for (uint32_t g = 0; g < t->groups; g++) {
        if (stopped(t)) {
            t->next = t->part_start + (uint64_t)g * t->blocks_per_group * SPB;
            return TRIM_STOPPED;
        }
        trim_result_t r = one_group(t, g, gdt_blocks, reserved, inodes_per_group, sparse);
        if (r != TRIM_OK)
            return r;
    }
    if (t->run_len) {
        run_found(t, t->run_start, t->run_len);
        t->run_len = 0;
    }
    return t->pass_result;
}

trim_result_t trim_survey(trim_t *t) {
    trim_result_t r = pass(t, false);
    if (r == TRIM_OK && t->runs > t->listed)
        say(t, "  ... and %u more", (unsigned)(t->runs - t->listed));
    return r;
}

trim_result_t trim_erase(trim_t *t) {
    return pass(t, true);
}
