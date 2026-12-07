// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card checker (fsck.h; design in docs/design/sd-check.md). The work is a state machine:
// every place that reads a sector can give up for lack of budget and be entered again later
// with nothing lost, so all progress lives in the fsck_t, never in locals across a read.
//
// The order of the work:
//   1. find the volume (sector 0, GPT or MBR) as FatFs's find_volume() does, then read and
//      check the boot sector as its mount_volume() does. SOS uses exFAT cards only
//      (docs/design/exfat-only.md): a FAT boot sector is refused, its type named;
//   2. exFAT's boot region (fsck_exfat.c): the boot checksum, then in pass 1 the allocation
//      bitmap and the up-case table;
//   3. one pass per window of clusters: walk the directory tree, following every chain and
//      marking the clusters it reaches in the window, then compare the window with the bitmap;
//   4. the summary.
// Per-entry problems are reported in pass 1 only; the later passes walk the same tree again
// and only mark clusters.

#include "files/fsck.h"
#include "files/fsck_repair.h"

#include "files/fsck_exfat.h"
#include "files/namehash.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECTOR            512u
#define DIRENT            32u
#define ENTRIES_PER_SEC   (SECTOR / DIRENT)
#define FAT_PER_SEC       (SECTOR / 4u)
#define MAX_FAT12         4085u         // ff.c: more clusters than this is FAT16
#define MAX_FAT16         65525u        // ff.c: more clusters than this is FAT32
#define NAME_UNITS        256u          // FF_MAX_LFN + 1: a long name and its terminator
#define PATH_LEN          256u
#define NO_LBA            UINT64_MAX
#define EXFAT_BAD         0xFFFFFFF7u
#define EXFAT_EOC         0xFFFFFFF8u   // this or above ends an exFAT chain
#define EXFAT_LAST        0xFFFFFFFFu   // what FatFs writes, and requires at the bitmap's end
#define DIR_ENTRIES_MAX_EX (0x10000000u / DIRENT) // ff.c's MAX_DIR_EX (256 MB) in entries
#define BITMAP_PER_SEC    (SECTOR * 8u) // clusters an allocation bitmap sector covers

// The repeated-name check (#999; docs/design/sd-check.md §5, "Repeated names"), per directory
// in pass 1: each name's namehash() (32 bits), one range of hashes at a time. A name whose bit
// in the bitmap is already set is a candidate; the next read of the directory counts how many
// names have each candidate's hash, and a hash counted twice is confirmed by comparing the
// names. tests/CMakeLists.txt builds test_fsck again with tiny sizes (FSCK_DUP_SMALL), so that its
// small directories take many ranges.
#ifdef FSCK_DUP_SMALL
#define DUP_BITS_LOG2     6u
#define DUP_LIST          8u
#define DUP_RANGE_NAMES   16u
#define DUP_KEYS          4u
#else
#define DUP_BITS_LOG2     16u           // the bitmap: 65,536 bits, 8 KB
#define DUP_LIST          512u          // candidates: half for the range being built, half for
                                        //   the one being counted (2 KB, and a count each)
#define DUP_RANGE_NAMES   5000u         // names a range is sized for once the scan has counted
                                        // them: about 190 candidates in the bitmap, under DUP_HALF
#define DUP_KEYS          32u           // a hash's first names that can be the compared one
#endif
#define DUP_BITS          (1u << DUP_BITS_LOG2)
#define DUP_HALF          (DUP_LIST / 2)
// The check's reads of a directory beyond the scan stop at DUP_WORK_MULT times its size (+16):
// a directory of n names takes about n / DUP_RANGE_NAMES + 2 reads, so 16 covers about 65,000
// names (more than twice the largest maildir seen, 24,000) while a damaged or crafted directory
// (names made to share hashes) costs at most 16 reads of itself; past it the directory is
// noted as not checked for repeats.
#define DUP_WORK_MULT     16u
#define DUP_SPACE         0x100000000ull // the hash space, [0, 2^32)

// FAT boot sector (to name a refused one), MBR and GPT offsets (the names of ff.c's).
#define BPB_BytsPerSec    11
#define BPB_SecPerClus    13
#define BPB_RsvdSecCnt    14
#define BPB_NumFATs       16
#define BPB_RootEntCnt    17
#define BPB_TotSec16      19
#define BPB_FATSz16       22
#define BPB_TotSec32      32
#define BPB_FATSz32       36
#define BS_FilSysType32   82
#define BS_55AA           510
#define MBR_Table         446
#define GPTH_Size         12
#define GPTH_Bcc          16
#define GPTH_PtOfs        72
#define GPTH_PtNum        80
#define GPTH_PteSize      84
#define GPTH_PtBcc        88
#define GPTE_FstLba       32
#define GPTE_LstLba       40              // the last sector, inclusive
#define SZ_GPTE           128u

// Directory entry fields.

static const uint8_t guid_ms_basic[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                          0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};

// What the helpers return.
enum { R_OK, R_YIELD, R_FAIL, R_END };

enum {
    ST_FIND0, ST_GPT_HEADER, ST_GPT_CRC, ST_GPT_SCAN, ST_MBR, ST_BPB,
    ST_PASS, ST_WALK, ST_FINISH, ST_DONE, ST_FAILED,
    ST_XBOOT, ST_XBITMAP, ST_XUPCASE, ST_XCOMPARE,
};

// The directory walk's states.
enum {
    WK_ROOT, WK_END,
    WK_XSCAN, WK_XSWEEP, WK_XNAMES, WK_XENTRY, WK_XCHAIN, WK_XPOP,
};

// How a chain ended (CH_RUN: not yet).
enum { CH_RUN, CH_EOC, CH_FREE, CH_BAD, CH_RANGE, CH_START_RANGE, CH_LOOP, CH_STOPPED };

// One chain being followed through the FAT. Loops are caught without memory: up to the length
// the entry needs the chain is just counted, and beyond it Brent's cycle detection runs (a
// tortoise that jumps to the hare at powers of two), so a long correct chain costs nothing
// extra and a loop is found within about twice its length. More steps than clusters is a loop
// in any case.
typedef struct {
    uint32_t start;
    uint32_t cur;               // the cluster whose FAT entry is read next
    uint32_t n;                 // clusters counted so far
    uint32_t expected;          // clusters the entry needs; Brent starts beyond
    uint32_t tort, power, lam;  // Brent's state
    uint32_t last;              // the last cluster counted
    uint32_t keep;              // the `expected`th cluster: where repair puts a trim's end mark
    uint32_t hits;              // clusters this chain found already marked in the window
    uint32_t bad;               // the value that broke the chain
    uint32_t frags;             // runs of consecutive clusters counted (#694)
    uint8_t status;
    bool brent;
    bool last_in;               // `last` is in this pass's window...
    bool last_hit;              // ...and was already marked when this chain reached it
} chain_t;

// A position in a directory: entry `ord`, in the `ci`th cluster of its chain, `clus`.
typedef struct {
    uint32_t clus, ci, ord;
} dirpos_t;

// A directory on the walk's stack (28 bytes).
typedef struct {
    uint32_t start;             // first cluster
    uint32_t nclus;             // clusters of its chain that can be read
    dirpos_t pos;               // the next entry to look at
    uint16_t path_len;          // its path's length in path[]
    uint16_t flags;             // exFAT: FR_*
    uint32_t limit;             // exFAT: entries that can be read
} frame_t;

#define FR_CONTIG   0x1u        // exFAT: NoFatChain, the clusters follow each other
#define FR_ENDED    0x2u        // exFAT: fsck_exfat_dir_end() was called

struct fsck {
    fsck_io_t io;
    fsck_fix_t *fix;            // repair's hooks (fsck_repair.h); NULL for a check
    fsck_result_t res;
    uint32_t budget;            // reads left in this step
    uint64_t reads;             // sectors read in all
    uint8_t state, wk;
    char why[48];

    // Finding the volume.
    unsigned vf_fmt;            // check_fs()'s answer for the last candidate
    uint32_t vf_i;
    uint32_t mbr_pt[4];
    uint32_t mbr_len[4];                // each entry's sector count (#558)
    uint64_t gpt_lba;
    uint32_t gpt_n, gpt_crc, gpt_want;
    uint64_t err_lba;

    // The volume.
    uint64_t vol_lba, fat_lba, data_lba;
    uint64_t part_end;                  // the end (exclusive) of the volume's partition, or of
                                        // the device
    uint32_t count, csize, cbytes, epc, root, dir_expected;
    uint32_t dir_max;                   // entries FatFs reads in a directory (MAX_DIR, MAX_DIR_EX)

    // Sector buffers and the sector each holds.
    uint8_t fatbuf[SECTOR], dirbuf[SECTOR], aux[SECTOR];
    uint64_t fat_buf_lba, dir_lba, aux_lba;

    // Passes.
    uint8_t *win;
    uint32_t win_bits;          // clusters per window
    uint32_t pass, win_lo, win_hi;
    uint32_t run_start, run_len;
    uint32_t steps, steps_max;

    // The walk.
    frame_t stack[FSCK_DEPTH_MAX];
    uint32_t depth;
    chain_t ch;
    uint16_t lfn[NAME_UNITS];   // the scan's long name, then the compared name (upcased)

    // The repeated-name check of the top directory (pass 1, DUP_*).
    uint8_t dup_bits[DUP_BITS / 8];
    uint32_t dup_list[DUP_LIST];    // [0, dup_old): the counted range's candidates, sorted;
    uint8_t dup_cnt[DUP_LIST];      //   then dup_new of the range being built; names per hash
    uint16_t dup_old, dup_new;
    uint64_t dup_lo, dup_hi;        // the range being built: hashes in [lo, hi)
    uint64_t dup_plo, dup_phi;      // the range being counted
    uint64_t dup_width;             // later ranges' width, from the scan's count
    uint32_t dup_names;             // names the scan counted
    uint16_t dup_conf, dup_ci;      // hashes counted twice (dup_list[0, conf)) and the one
    uint32_t dup_occ, dup_key;      //   being compared: its names seen, the compared one's
    uint32_t dup_matched;           //   number, the names (< DUP_KEYS) found to repeat one
    uint64_t dup_max, dup_used;     // reads the check may take beyond the scan, and took
    uint64_t dup_from;              // f->reads when the running read of the directory began
    bool dup_off;                   // stopped (DUP_WORK_MULT): the directory is noted
    char path[PATH_LEN];
    char frag_path[PATH_LEN];   // the most fragmented file (#694)
    uint16_t path_len;
    char line[FSCK_LINE_MAX];


    // exFAT: the pieces of fsck_exfat.c, and what the walk keeps between directories.
    fsck_exfat_upcase_fn upcase;
    fsck_exfat_geom_t geom;
    union {
        fsck_exfat_boot_t boot;     // before the passes
        fsck_exfat_upcase_t up;     // after pass 1's walk
    } xb;
    fsck_exfat_dir_t xd;            // one reader for every directory
    fsck_bitcmp_t cmp;              // the window against the bitmap, runs carried across passes
    uint32_t root_bitmaps, root_upcases, root_labels;   // the root's reader's, while away
    uint32_t bm_first, up_first, up_length, up_sum;
    bool bm_ok, up_ok;              // usable entries found in pass 1
    bool x_enter;                   // the chain followed is a directory's, to read next
    bool x_sized;                   // ...and its size is checked against it
    bool x_next;                    // the up-case table: the next cluster is to be found
    bool x_cut;                     // ...the table's chain ended early
    bool x_cross_lines;             // an entry was named as cross-linked
    uint64_t x_len;                 // the length of the set being followed
    uint32_t x_clus, x_sec, x_k;    // the bitmap's or up-case table's cluster, sector, sector
    uint16_t key_len;               // the compared name's length (in lfn[])
};

// --- small helpers --------------------------------------------------------------------------

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p) {
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static bool is_pow2(uint32_t v) {
    return v && !(v & (v - 1));
}

// CRC-32 as FatFs computes it for GPT (bit by bit, reflected 0xEDB88320).
static uint32_t crc32_add(uint32_t crc, uint8_t d) {
    crc ^= d;
    for (int b = 0; b < 8; b++)
        crc = (crc & 1) ? crc >> 1 ^ 0xEDB88320u : crc >> 1;
    return crc;
}

static const char *plural(uint32_t n, const char *one, const char *many) {
    return n == 1 ? one : many;
}

// "512 bytes", "32 KB", "1.5 MB": whole units, or one decimal when not whole.
static void fmt_size(char *out, size_t n, uint64_t bytes) {
    static const char *const units[] = {"bytes", "KB", "MB", "GB", "TB"};
    unsigned u = 0;
    uint64_t div = 1;
    while (u < 4 && bytes >= div * 1024)
        div *= 1024, u++;
    uint64_t whole = bytes / div, tenth = (bytes % div) * 10 / div;
    if (tenth)
        snprintf(out, n, "%" PRIu64 ".%" PRIu64 " %s", whole, tenth, units[u]);
    else
        snprintf(out, n, "%" PRIu64 " %s", whole, units[u]);
}

// One problem or note: counted always, handed to report() while under FSCK_REPORT_MAX.
__attribute__((format(printf, 3, 4)))
static void emit(fsck_t *f, bool note, const char *fmt, ...) {
    if (note)
        f->res.notes++;
    else
        f->res.problems++;
    if (f->res.reported >= FSCK_REPORT_MAX || !f->io.report)
        return;
    size_t at = 0;
    if (note) {
        memcpy(f->line, "note: ", 6);
        at = 6;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(f->line + at, sizeof(f->line) - at, fmt, ap);
    va_end(ap);
    f->res.reported++;
    f->io.report(f->io.ctx, f->line);
}

// The path of the entry or directory being looked at ("/" for the root).
static const char *path(const fsck_t *f) {
    return f->path_len ? f->path : "/";
}

static void refuse(fsck_t *f, const char *why) {
    f->res.why = why;
    f->state = ST_FAILED;
}

// What repair's hooks answer: FSCK_FIX_FAIL (a write failed) stops the run at once.
static int fixed(fsck_t *f, int rc) {
    if (rc == FSCK_FIX_FAIL) {
        refuse(f, fsck_fix_why(f->fix));
        return R_FAIL;
    }
    return rc == FSCK_FIX_YIELD ? R_YIELD : R_OK;
}

// One sector into `buf`, if the budget allows. R_FAIL: the device refused it, or it is past the
// device's end (f->err_lba says which).
static int rd(fsck_t *f, uint64_t lba, uint8_t *buf) {
    if (!f->budget)
        return R_YIELD;
    f->budget--;
    f->reads++;
    if (lba >= f->io.sectors || !f->io.read(f->io.ctx, lba, 1, buf)) {
        f->err_lba = lba;
        return R_FAIL;
    }
    return R_OK;
}

// FAT entry `c` (top 4 bits dropped), through the one-sector FAT cache.
static int fat_get(fsck_t *f, uint32_t c, uint32_t *v) {
    uint64_t lba = f->fat_lba + c / FAT_PER_SEC;
    if (f->fat_buf_lba != lba) {
        int r = rd(f, lba, f->fatbuf);
        if (r != R_OK) {
            if (r == R_FAIL)
                f->fat_buf_lba = NO_LBA;
            return r;
        }
        f->fat_buf_lba = lba;
    }
    *v = le32(f->fatbuf + (c % FAT_PER_SEC) * 4);
    return R_OK;
}

static uint64_t clus_lba(const fsck_t *f, uint32_t c) {
    return f->data_lba + (uint64_t)(c - 2) * f->csize;
}

static bool in_window(const fsck_t *f, uint32_t c) {
    return c >= f->win_lo && c < f->win_hi;
}

// Mark cluster `c` (in the window) as reached; true if it already was.
static bool mark(fsck_t *f, uint32_t c) {
    uint32_t i = c - f->win_lo;
    uint8_t m = (uint8_t)(1u << (i & 7));
    bool was = f->win[i >> 3] & m;
    f->win[i >> 3] |= m;
    return was;
}

static bool marked(const fsck_t *f, uint32_t c) {
    uint32_t i = c - f->win_lo;
    return f->win[i >> 3] & (1u << (i & 7));
}

// --- finding the volume (ff.c's check_fs(), find_volume(), test_gpt_header()) ---------------

// What a sector is: 0 a FAT VBR, 1 an exFAT VBR, 2 not a VBR but a valid boot sector (0x55AA),
// 3 neither. ff.c's check_fs() exactly, with FF_MIN_SS = FF_MAX_SS = 512.
static unsigned check_fs(const uint8_t *b) {
    uint16_t sign = le16(b + BS_55AA);
    if (sign == 0xAA55 && !memcmp(b, "\xEB\x76\x90" "EXFAT   ", 11))
        return 1;
    uint8_t j = b[0];
    if (j == 0xEB || j == 0xE9 || j == 0xE8) {
        if (sign == 0xAA55 && !memcmp(b + BS_FilSysType32, "FAT32   ", 8))
            return 0;
        // Early MS-DOS volumes have neither 0x55AA nor the type string: a plausible BPB.
        uint8_t spc = b[BPB_SecPerClus];
        if (le16(b + BPB_BytsPerSec) == SECTOR && is_pow2(spc)
                && le16(b + BPB_RsvdSecCnt) != 0 && (unsigned)b[BPB_NumFATs] - 1u <= 1u
                && le16(b + BPB_RootEntCnt) != 0
                && (le16(b + BPB_TotSec16) >= 128 || le32(b + BPB_TotSec32) >= 0x10000)
                && le16(b + BPB_FATSz16) != 0)
            return 0;
    }
    return sign == 0xAA55 ? 2 : 3;
}

static bool test_gpt_header(const uint8_t *h) {
    if (memcmp(h, "EFI PART" "\0\0\1", 12))     // signature and version 1.0
        return false;
    uint32_t hlen = le32(h + GPTH_Size);
    if (hlen < 92 || hlen > SECTOR)
        return false;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < hlen; i++)
        crc = crc32_add(crc, (i >= GPTH_Bcc && i < GPTH_Bcc + 4) ? 0 : h[i]);
    return ~crc == le32(h + GPTH_Bcc) && le32(h + GPTH_PteSize) == SZ_GPTE
        && le32(h + GPTH_PtNum) <= 128;
}

static int fail_read(fsck_t *f) {
    snprintf(f->why, sizeof(f->why), "read error at sector %" PRIu64, f->err_lba);
    refuse(f, f->why);
    return R_OK;
}

// The volume at `lba`, in a partition ending (exclusive) at `end`: what its partition table says,
// for no repair to write past it (#558). An end that makes no sense is the device's.
static void found(fsck_t *f, uint64_t lba, unsigned fmt, uint64_t end) {
    f->part_end = end > lba && end <= f->io.sectors ? end : f->io.sectors;
    f->vol_lba = lba;
    f->vf_fmt = fmt;
    f->state = ST_BPB;                          // the VBR is in aux
}

static int st_find0(fsck_t *f) {
    int r = rd(f, 0, f->aux);
    if (r == R_YIELD)
        return r;
    if (r == R_FAIL)
        return fail_read(f);
    unsigned fmt = check_fs(f->aux);
    if (fmt <= 1) {
        found(f, 0, fmt, f->io.sectors);        // no partition table
    } else if (fmt == 3) {
        refuse(f, "no FAT32 or exFAT volume");
    } else if (f->aux[MBR_Table + 4] == 0xEE) {
        f->state = ST_GPT_HEADER;               // a protective MBR
    } else {
        // The type bytes are ignored, as FatFs ignores them.
        for (unsigned i = 0; i < 4; i++) {
            f->mbr_pt[i] = le32(f->aux + MBR_Table + i * 16 + 8);
            f->mbr_len[i] = le32(f->aux + MBR_Table + i * 16 + 12);
        }
        f->vf_i = 0;
        f->vf_fmt = 3;
        f->state = ST_MBR;
    }
    return R_OK;
}

static int st_gpt_header(fsck_t *f) {
    int r = rd(f, 1, f->aux);
    if (r == R_YIELD)
        return r;
    if (r == R_FAIL)
        return fail_read(f);
    if (!test_gpt_header(f->aux)) {
        refuse(f, "no FAT32 or exFAT volume");
        return R_OK;
    }
    f->gpt_n = le32(f->aux + GPTH_PtNum);
    f->gpt_lba = le64(f->aux + GPTH_PtOfs);
    f->gpt_want = le32(f->aux + GPTH_PtBcc);
    f->gpt_crc = 0xFFFFFFFFu;
    f->vf_i = 0;
    f->state = ST_GPT_CRC;
    return R_OK;
}

// The entry array's CRC, which FatFs doesn't check: a mismatch is reported, then the check
// goes on.
static int st_gpt_crc(fsck_t *f) {
    uint32_t bytes = f->gpt_n * SZ_GPTE, nsec = (bytes + SECTOR - 1) / SECTOR;
    while (f->vf_i < nsec) {
        int r = rd(f, f->gpt_lba + f->vf_i, f->dirbuf);
        if (r == R_YIELD)
            return r;
        if (r == R_FAIL)
            return fail_read(f);
        uint32_t n = bytes - f->vf_i * SECTOR;
        if (n > SECTOR)
            n = SECTOR;
        for (uint32_t i = 0; i < n; i++)
            f->gpt_crc = crc32_add(f->gpt_crc, f->dirbuf[i]);
        f->vf_i++;
    }
    if (~f->gpt_crc != f->gpt_want)
        emit(f, false, "GPT: the partition entry array's CRC is wrong");
    f->dir_lba = NO_LBA;
    f->vf_i = 0;
    f->state = ST_GPT_SCAN;
    return R_OK;
}

// The first Microsoft basic data partition whose first sector is a VBR.
static int st_gpt_scan(fsck_t *f) {
    while (f->vf_i < f->gpt_n) {
        uint64_t lba = f->gpt_lba + f->vf_i * SZ_GPTE / SECTOR;
        uint32_t ofs = f->vf_i * SZ_GPTE % SECTOR;
        if (f->dir_lba != lba) {
            int r = rd(f, lba, f->dirbuf);
            if (r == R_YIELD)
                return r;
            if (r == R_FAIL)
                return fail_read(f);
            f->dir_lba = lba;
        }
        if (!memcmp(f->dirbuf + ofs, guid_ms_basic, 16)) {
            uint64_t first = le64(f->dirbuf + ofs + GPTE_FstLba);
            uint64_t last = le64(f->dirbuf + ofs + GPTE_LstLba);
            int r = rd(f, first, f->aux);
            if (r == R_YIELD)
                return r;
            unsigned fmt = r == R_FAIL ? 4 : check_fs(f->aux);
            if (fmt <= 1) {
                found(f, first, fmt, last + 1);
                return R_OK;
            }
        }
        f->vf_i++;
    }
    refuse(f, "no FAT32 or exFAT volume");
    return R_OK;
}

// The four entries' start sectors in order, skipping 0; the last one tried decides between
// "no volume" and a read error, as in FatFs.
static int st_mbr(fsck_t *f) {
    while (f->vf_i < 4) {
        uint32_t lba = f->mbr_pt[f->vf_i];
        if (lba) {
            int r = rd(f, lba, f->aux);
            if (r == R_YIELD)
                return r;
            f->vf_fmt = r == R_FAIL ? 4 : check_fs(f->aux);
            if (f->vf_fmt <= 1) {
                found(f, lba, f->vf_fmt, (uint64_t)lba + f->mbr_len[f->vf_i]);
                return R_OK;
            }
        } else {
            f->vf_fmt = 3;
        }
        f->vf_i++;
    }
    if (f->vf_fmt == 4)
        return fail_read(f);
    refuse(f, "no FAT32 or exFAT volume");
    return R_OK;
}

static int st_xbpb(fsck_t *f);

// A FAT boot sector's type as FatFs's mount_volume() tells it, by the cluster count: what the
// refusal names (SOS uses exFAT cards only, docs/design/exfat-only.md). "FAT" when the count
// can't be worked out.
static const char *fat_name(const uint8_t *b) {
    uint32_t fasize = le16(b + BPB_FATSz16);
    if (!fasize)
        fasize = le32(b + BPB_FATSz32);
    uint32_t tsect = le16(b + BPB_TotSec16);
    if (!tsect)
        tsect = le32(b + BPB_TotSec32);
    uint8_t csize = b[BPB_SecPerClus];
    uint64_t sysect = le16(b + BPB_RsvdSecCnt) + (uint64_t)fasize * b[BPB_NumFATs]
                    + le16(b + BPB_RootEntCnt) / ENTRIES_PER_SEC;
    if (!csize || tsect < sysect)
        return "FAT";
    uint64_t nclst = (tsect - sysect) / csize;
    return nclst <= MAX_FAT12 ? "FAT12" : nclst <= MAX_FAT16 ? "FAT16" : "FAT32";
}

// The boot sector (in aux): exFAT's is checked (st_xbpb()); a FAT one is refused, named.
static int st_bpb(fsck_t *f) {
    f->res.volume_lba = f->vol_lba;
    if (f->vf_fmt == 1)
        return st_xbpb(f);
    f->res.not_exfat = fat_name(f->aux);
    snprintf(f->why, sizeof(f->why), "the card is %s; SOS uses exFAT cards only",
             f->res.not_exfat);
    refuse(f, f->why);
    return R_OK;
}

// --- chains ---------------------------------------------------------------------------------

static void chain_start(fsck_t *f, uint32_t start, uint32_t expected) {
    chain_t *ch = &f->ch;
    memset(ch, 0, sizeof(*ch));
    ch->start = ch->cur = start;
    ch->expected = expected;
    if (start < 2 || start > f->count + 1) {
        ch->status = CH_START_RANGE;
        ch->bad = start;
    }
}

// Follow the chain to its end, marking what it reaches in the window.
static int chain_run(fsck_t *f) {
    chain_t *ch = &f->ch;
    while (ch->status == CH_RUN) {
        if (f->steps >= f->steps_max) {
            ch->status = CH_STOPPED;
            break;
        }
        uint32_t c = ch->cur, v;
        int r = fat_get(f, c, &v);
        if (r != R_OK)
            return r;
        f->steps++;
        if (v == 0 || v == EXFAT_BAD) {        // c isn't in use: the chain is broken before it
            ch->status = v ? CH_BAD : CH_FREE;
            ch->bad = c;
            break;
        }
        ch->n++;
        if (ch->n == 1)
            ch->frags = 1;
        ch->last = c;
        if (ch->n == ch->expected)
            ch->keep = c;
        ch->last_in = in_window(f, c);
        ch->last_hit = ch->last_in && mark(f, c);
        if (ch->last_hit) {
            ch->hits++;
            f->res.cross_linked++;
        }
        if (v >= EXFAT_EOC) {
            ch->status = CH_EOC;
            break;
        }
        if (v < 2 || v > f->count + 1) {
            ch->status = CH_RANGE;
            ch->bad = v;
            break;
        }
        if (ch->n > f->count) {
            ch->status = CH_LOOP;
            break;
        }
        if (!ch->brent) {
            if (ch->n >= ch->expected) {
                ch->brent = true;
                ch->tort = v;
                ch->power = 1;
                ch->lam = 0;
            }
        } else {
            ch->lam++;
            if (v == ch->tort) {
                ch->status = CH_LOOP;
                break;
            }
            if (ch->lam == ch->power) {
                ch->tort = v;
                ch->power <<= 1;
                ch->lam = 0;
            }
        }
        if (v != c + 1)
            ch->frags++;                // the next cluster starts a new run
        ch->cur = v;
    }
    if (ch->status == CH_LOOP) {
        // A loop's second visits marked clusters it had marked itself: not cross-links.
        f->res.cross_linked -= ch->hits;
        ch->hits = 0;
    }
    return R_OK;
}

// Pass 1: how the chain broke, if it did.
static void report_chain(fsck_t *f) {
    const chain_t *ch = &f->ch;
    switch (ch->status) {
    case CH_START_RANGE:
        emit(f, false, "%s: bad start cluster %" PRIu32, path(f), ch->bad);
        break;
    case CH_FREE:
        emit(f, false, "%s: chain reaches free cluster %" PRIu32, path(f), ch->bad);
        break;
    case CH_BAD:
        emit(f, false, "%s: chain reaches bad cluster %" PRIu32, path(f), ch->bad);
        break;
    case CH_RANGE:
        emit(f, false, "%s: bad cluster number %" PRIu32 " after cluster %" PRIu32, path(f),
             ch->bad, ch->last);
        break;
    case CH_LOOP:
        emit(f, false, "%s: chain loops", path(f));
        break;
    }
}

// Any pass: chains that share a cluster share their last one (one successor per FAT entry), so
// an entry is cross-linked with an earlier one exactly when its last cluster was already
// marked. Reported in the pass whose window holds that cluster: once, whatever the window.
static void report_cross_link(fsck_t *f) {
    const chain_t *ch = &f->ch;
    if (ch->status != CH_LOOP && ch->n && ch->last_in && ch->last_hit
            && f->res.kind == FSCK_KIND_EXFAT) {
        // exFAT: NoFatChain runs share any part of a chain, so this is only its last cluster.
        f->x_cross_lines = true;
        emit(f, false, "%s: cross-linked with an earlier entry (at cluster %" PRIu32 ")", path(f),
             ch->last);
    } else if (ch->status != CH_LOOP && ch->n && ch->last_in && ch->last_hit)
        emit(f, false, "%s: cross-linked with an earlier entry (both end at cluster %" PRIu32 ")",
             path(f), ch->last);
}

// --- directory entries and names ------------------------------------------------------------

// Case folding: the blocks of FatFs's ff_wtoupper() table (ffunicode.c) for the ranges in
// fsck.h. A block is `count` code units from `base`, shifted by `shift`, or in case pairs
// (even upper, odd lower, counted from base) when `shift` is 0.
typedef struct {
    uint16_t base;
    uint8_t count;
    int8_t shift;
} fold_block_t;

static const fold_block_t fold_blocks[] = {
    {0x0061, 26, -32}, {0x00E0, 23, -32}, {0x00F8, 7, -32},
    {0x0100, 48, 0}, {0x0132, 6, 0}, {0x0139, 16, 0}, {0x014A, 46, 0}, {0x0179, 6, 0},
    {0x03B1, 17, -32}, {0x03C4, 8, -32}, {0x03D8, 24, 0},
    {0x0430, 32, -32}, {0x0450, 16, -80}, {0x0460, 34, 0}, {0x048A, 54, 0}, {0x04C1, 14, 0},
    {0x04D0, 68, 0},
};

static const uint16_t fold_single[][2] = {
    {0x00FF, 0x0178}, {0x037B, 0x03FD}, {0x037C, 0x03FE}, {0x037D, 0x03FF},
    {0x03AC, 0x0386}, {0x03AD, 0x0388}, {0x03AE, 0x0389}, {0x03AF, 0x038A},
    {0x03C2, 0x03A3}, {0x03C3, 0x03A3}, {0x03CC, 0x038C}, {0x03CD, 0x038E}, {0x03CE, 0x038F},
    {0x03F2, 0x03F9}, {0x03F8, 0x03F7}, {0x03FB, 0x03FA}, {0x04CF, 0x04C0},
};

uint16_t fsck_upcase(uint16_t c) {
    for (size_t i = 0; i < sizeof(fold_blocks) / sizeof(fold_blocks[0]); i++) {
        const fold_block_t *b = &fold_blocks[i];
        if (c >= b->base && c < b->base + b->count) {
            if (b->shift)
                return (uint16_t)(c + b->shift);
            return (uint16_t)(c - ((c - b->base) & 1));
        }
    }
    for (size_t i = 0; i < sizeof(fold_single) / sizeof(fold_single[0]); i++)
        if (fold_single[i][0] == c)
            return fold_single[i][1];
    return c;
}

// One code point onto the path as UTF-8; false (and "..." added) when the path is full.
static bool path_put(fsck_t *f, uint32_t cp) {
    if (cp < 0x20 || cp == 0x7F || (cp >= 0xD800 && cp < 0xE000))
        cp = '?';                               // shown, not trusted
    uint8_t u[4];
    unsigned n;
    if (cp < 0x80) {
        u[0] = (uint8_t)cp;
        n = 1;
    } else if (cp < 0x800) {
        u[0] = (uint8_t)(0xC0 | cp >> 6);
        u[1] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        u[0] = (uint8_t)(0xE0 | cp >> 12);
        u[1] = (uint8_t)(0x80 | (cp >> 6 & 0x3F));
        u[2] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        u[0] = (uint8_t)(0xF0 | cp >> 18);
        u[1] = (uint8_t)(0x80 | (cp >> 12 & 0x3F));
        u[2] = (uint8_t)(0x80 | (cp >> 6 & 0x3F));
        u[3] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (f->path_len + n + 4 > PATH_LEN) {       // room kept for "..." and the terminator
        if (f->path_len < 3 || memcmp(f->path + f->path_len - 3, "...", 3)) {
            memcpy(f->path + f->path_len, "...", 3);
            f->path_len = (uint16_t)(f->path_len + 3);
        }
        f->path[f->path_len] = 0;
        return false;
    }
    memcpy(f->path + f->path_len, u, n);
    f->path_len = (uint16_t)(f->path_len + n);
    f->path[f->path_len] = 0;
    return true;
}

static void path_cut(fsck_t *f, uint16_t len) {
    f->path_len = len;
    f->path[len] = 0;
}

// Entry p->ord of the directory whose readable chain is `nclus` clusters, into `buf` (which
// holds sector *buf_lba). R_END past the chain or the entries FatFs reads (f->dir_max). A
// chain that goes on past those isn't walked whole: nothing it might hold is freed.
static int dir_get(fsck_t *f, uint32_t nclus, dirpos_t *p, uint8_t *buf, uint64_t *buf_lba,
                   const uint8_t **e) {
    if (p->ord / f->epc >= nclus)
        return R_END;
    if (p->ord >= f->dir_max) {
        fsck_fix_unread(f->fix);
        return R_END;
    }
    while (p->ci < p->ord / f->epc) {
        uint32_t v;
        int r = fat_get(f, p->clus, &v);
        if (r != R_OK)
            return r;
        if (v < 2 || v > f->count + 1)
            return R_END;                       // the chain changed since it was followed
        p->clus = v;
        p->ci++;
    }
    uint64_t lba = clus_lba(f, p->clus) + (p->ord % f->epc) / ENTRIES_PER_SEC;
    if (*buf_lba != lba) {
        int r = rd(f, lba, buf);
        if (r != R_OK) {
            if (r == R_FAIL)
                *buf_lba = NO_LBA;
            return r;
        }
        *buf_lba = lba;
    }
    *e = buf + (p->ord % ENTRIES_PER_SEC) * DIRENT;
    return R_OK;
}

// --- the walk -------------------------------------------------------------------------------

static frame_t *top(fsck_t *f) {
    return &f->stack[f->depth - 1];
}

static void stop_walk(fsck_t *f) {
    fsck_fix_unread(f->fix);
    if (f->pass == 1)
        emit(f, false, "stopped walking the directories: chains overlap too much "
             "(the check is incomplete)");
    f->wk = WK_END;
}

// Pass 1: the top directory goes on past the entries FatFs reads; dir_get() stopped there.
static void note_cut(fsck_t *f) {
    path_cut(f, top(f)->path_len);
    emit(f, true, "%s: more than %" PRIu32 " entries: the rest isn't checked, and nothing "
         "is freed", path(f), f->dir_max);
}

// The stack index of the directory starting at `start` (0, FatFs's root, is the root), or -1.
static int on_stack(const fsck_t *f, uint32_t start) {
    if (!start)
        return 0;
    for (uint32_t i = 0; i < f->depth; i++)
        if (f->stack[i].start == start)
            return (int)i;
    return -1;
}

// Repair, pass 1: a file's chain longer than the file (of `size` bytes) gets an end mark at the
// last cluster the file needs (fsck_repair.h).
static int fix_trim(fsck_t *f, uint64_t size) {
    uint64_t need = size ? (size - 1) / f->cbytes + 1 : 0;
    uint32_t v;
    int rc = fsck_fix_trim(f->fix, need < f->ch.n ? (uint32_t)need : f->ch.n, f->ch.n);
    if (rc != FSCK_FIX_LOAD)
        return fixed(f, rc);
    int r = fat_get(f, f->ch.keep, &v);
    if (r != R_OK)
        return r;
    return fixed(f, fsck_fix_end_mark(f->fix, f->fatbuf, f->fat_buf_lba, f->ch.keep));
}

// Pass 1, a file's chain followed to its end: count its fragments (#694).
static void count_fragments(fsck_t *f) {
    const chain_t *ch = &f->ch;
    if (f->pass != 1 || ch->status != CH_EOC || !ch->n)
        return;
    if (ch->frags > 1)
        f->res.fragmented++;
    if (ch->frags > f->res.max_fragments) {
        f->res.max_fragments = ch->frags;
        if (ch->frags > 1)
            snprintf(f->frag_path, sizeof(f->frag_path), "%s", path(f));
    }
}

// --- the exFAT walk -------------------------------------------------------------------------
//
// In pass 1 each directory is scanned first (every entry through fsck_exfat.c's reader, its
// problems reported, repeated names looked for), then read again for its entries' clusters,
// entering directories as they come; later passes only do the second.
// There is one reader (f->xd, about 600 bytes) for the whole walk. While a subdirectory is
// read, its parent's reader is gone; when the walk comes back, a fresh reader picks the parent
// up at the entry after the directory's set (frame pos.ord), which is all the clusters need: a
// reader holds nothing between sets but the next index and, in the root, the critical entries
// it has seen (kept in root_bitmaps, root_upcases and root_labels meanwhile). Every read goes
// through dir_get() or chain_run(), which give up for lack of budget before anything changes,
// and an entry is fed to the reader only once it is in memory, so a step can stop anywhere: a
// set handed back stays in the reader until its clusters are followed.

// The set's name onto the path ("/<name>"), or for one without a name (a set whose name
// wasn't read, or one of the root's critical entries) ": <kind> entry <n>", as fsck_exfat.c's
// lines name it.
static void xpath_add(fsck_t *f, const fsck_exfat_set_t *s) {
    if (s->kind == FSCK_EXFAT_FILE && s->name_have) {
        if (!path_put(f, '/'))
            return;
        for (uint32_t i = 0; i < s->name_have && s->name[i]; i++) {   // as FatFs, to a 0
            uint32_t cp = s->name[i];
            if (cp >= 0xD800 && cp < 0xDC00 && i + 1u < s->name_have && s->name[i + 1] >= 0xDC00
                    && s->name[i + 1] < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (s->name[i + 1] - 0xDC00u);
                i++;
            }
            if (!path_put(f, cp))
                return;
        }
        return;
    }
    if (!f->path_len && !path_put(f, '/'))
        return;
    char tag[48];
    snprintf(tag, sizeof(tag), ": %s entry %" PRIu32, fsck_exfat_kind_name(s->kind), s->index);
    for (const char *p = tag; *p; p++)
        if (!path_put(f, (uint8_t)*p))
            return;
}

// Entry ord of the directory `fr`, into `buf` (which holds sector *buf_lba): dir_get() for
// exFAT, where a NoFatChain directory's clusters follow each other and the FAT isn't read.
static int xdir_get(fsck_t *f, const frame_t *fr, dirpos_t *p, uint8_t *buf, uint64_t *buf_lba,
                    const uint8_t **e) {
    if (p->ord >= fr->limit)
        return R_END;
    if (fr->flags & FR_CONTIG) {
        p->ci = p->ord / f->epc;
        p->clus = fr->start + p->ci;
    }
    return dir_get(f, fr->nclus, p, buf, buf_lba, e);
}

// The reader set up for the top directory, from its start (`index` 0) or, coming back to it,
// from entry `index`. A reader between two sets holds only the next index and, in the root,
// the critical entries seen (which decide whether a second bitmap or up-case table is used).
static void xdir_open(fsck_t *f, uint32_t index) {
    bool root = f->depth == 1;
    fsck_exfat_dir_begin(&f->xd, &f->geom, f->upcase, root);
    f->xd.index = index;
    if (root && index) {
        f->xd.bitmaps = f->root_bitmaps;
        f->xd.upcases = f->root_upcases;
        f->xd.labels = f->root_labels;
    }
}

// --- repeated names (#999) ------------------------------------------------------------------
//
// Per directory, in pass 1. The scan hashes each name (namehash(), after f->upcase, as FatFs's
// dir_find() compares them) and builds the first range of hashes: a name whose bit in dup_bits
// is already set is a candidate. When a range's candidates fill DUP_HALF, its end halves and
// those past it wait for a later range. Each later read of the directory (a sweep) builds the
// next range, sized from the scan's count, and counts how many names have each of the last
// range's candidates' hashes. A hash counted twice is then confirmed by reading the directory
// once more, comparing those names (a hash alone is never reported: about one pair of different
// names shares one in 100,000). The reads beyond the scan stop at dup_max (DUP_WORK_MULT).

static void dup_begin(fsck_t *f, const frame_t *fr) {
    memset(f->dup_bits, 0, sizeof(f->dup_bits));
    f->dup_old = f->dup_new = 0;
    f->dup_lo = 0;
    f->dup_hi = DUP_SPACE;
    f->dup_plo = f->dup_phi = 0;
    f->dup_width = DUP_SPACE;
    f->dup_names = 0;
    f->dup_conf = f->dup_ci = 0;
    f->dup_max = DUP_WORK_MULT * (uint64_t)fr->nclus * f->csize + 16;
    f->dup_used = 0;
    f->dup_off = false;
}

// The hash of the set's name, if the check takes it: whole names, in sets FatFs can read their
// name from.
static bool dup_hash(const fsck_t *f, const fsck_exfat_set_t *s, uint32_t *h) {
    if (f->dup_off || s->kind != FSCK_EXFAT_FILE || !s->name_have || s->name_have != s->name_len
            || (s->problems & (FSCK_EXFAT_S_SHORT | FSCK_EXFAT_S_NO_STREAM | FSCK_EXFAT_S_NOT_NAME
                               | FSCK_EXFAT_S_NAME_ENTRIES)))
        return false;
    uint32_t v = NAMEHASH_INIT;
    for (uint32_t i = 0; i < s->name_len; i++)
        v = namehash_step(v, (uint16_t)f->upcase(s->name[i]));
    *h = v;
    return true;
}

static int dup_cmp(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

// Sort `n` hashes and drop repeats; the count left.
static uint16_t dup_sort(uint32_t *v, uint16_t n) {
    if (n < 2)
        return n;
    qsort(v, n, sizeof(*v), dup_cmp);
    uint16_t k = 1;
    for (uint16_t i = 1; i < n; i++)
        if (v[i] != v[k - 1])
            v[k++] = v[i];
    return k;
}

// The range being built has DUP_HALF candidates: keep each hash once, then halve the range
// until at most half of DUP_HALF are left (a range of one hash keeps at most one).
static void dup_shrink(fsck_t *f) {
    uint32_t *v = f->dup_list + f->dup_old;
    f->dup_new = dup_sort(v, f->dup_new);
    while (f->dup_new > DUP_HALF / 2) {
        f->dup_hi = f->dup_lo + (f->dup_hi - f->dup_lo) / 2;
        while (f->dup_new && v[f->dup_new - 1] >= f->dup_hi)
            f->dup_new--;
    }
}

// One name's hash `h`, in the scan or a sweep: counted if it is one of the counted range's
// candidates, and put in the range being built.
static void dup_add(fsck_t *f, uint32_t h) {
    if (f->dup_old && h >= f->dup_plo && h < f->dup_phi) {
        const uint32_t *hit = bsearch(&h, f->dup_list, f->dup_old, sizeof(h), dup_cmp);
        if (hit && f->dup_cnt[hit - f->dup_list] < UINT8_MAX)
            f->dup_cnt[hit - f->dup_list]++;
    }
    if (h < f->dup_lo || h >= f->dup_hi)
        return;
    uint32_t i = (h * 2654435761u) >> (32 - DUP_BITS_LOG2);    // Knuth's: every bit of h counts
    uint8_t m = (uint8_t)(1u << (i & 7));
    if (!(f->dup_bits[i >> 3] & m)) {
        f->dup_bits[i >> 3] |= m;
        return;
    }
    if (f->dup_new == DUP_HALF)
        dup_shrink(f);
    if (h < f->dup_hi)
        f->dup_list[f->dup_old + f->dup_new++] = h;
}

// The check stops for this directory: noted, with `why`, and counted in the summary.
static void dup_stop(fsck_t *f, const char *why) {
    f->dup_off = true;
    f->res.dup_unchecked++;
    path_cut(f, top(f)->path_len);
    emit(f, true, "%s: repeated names not checked (%s)", path(f), why);
}

// dup_stop() at the work cap (dup_max).
static void dup_stop_cap(fsck_t *f) {
    char why[64];                       // 24 + up to 20 digits + 8 + NUL
    snprintf(why, sizeof(why), "the check stopped after %" PRIu64 " sectors", f->dup_used);
    dup_stop(f, why);
}

// WK_XNAMES: a name whose hash is the one being compared (dup_list[dup_ci]). The dup_key-th
// such name is the compared one; a later one equal to it repeats it, and is reported (once: one
// found to repeat isn't compared again, nor taken as the compared one).
static void dup_name(fsck_t *f, const fsck_exfat_set_t *s) {
    uint32_t occ = f->dup_occ++;
    if (occ == f->dup_key) {
        for (uint32_t i = 0; i < s->name_len; i++)
            f->lfn[i] = (uint16_t)f->upcase(s->name[i]);
        f->lfn[s->name_len] = 0;
        f->key_len = s->name_len;
        return;
    }
    if (occ < f->dup_key || (occ < DUP_KEYS && (f->dup_matched >> occ & 1)))
        return;
    if (s->name_len != f->key_len)
        return;
    for (uint32_t i = 0; i < s->name_len; i++)
        if ((uint16_t)f->upcase(s->name[i]) != f->lfn[i])
            return;
    if (occ < DUP_KEYS)
        f->dup_matched |= 1u << occ;
    xpath_add(f, s);
    emit(f, false, "%s: name repeated in the directory", path(f));
    path_cut(f, top(f)->path_len);
}

// A read of the directory for the check (the scan, a sweep or a comparison, f->wk) is over:
// the next one's walk state, or WK_XENTRY when the check is done with the directory.
static uint8_t dup_after_read(fsck_t *f) {
    if (f->dup_off)
        return WK_XENTRY;
    if (f->wk == WK_XNAMES) {
        // The next name of this hash that may repeat a later one is compared next.
        uint32_t end = f->dup_occ < DUP_KEYS ? f->dup_occ : DUP_KEYS;
        for (uint32_t k = f->dup_key + 1; k + 1 < f->dup_occ && k < end; k++)
            if (!(f->dup_matched >> k & 1)) {
                f->dup_key = k;
                f->dup_occ = 0;
                return WK_XNAMES;
            }
        // Names past the first DUP_KEYS were compared with those, but not with each other: with
        // DUP_KEYS + 1 that leaves no pair, with more it does.
        if (f->dup_occ > DUP_KEYS + 1) {
            char why[48];
            snprintf(why, sizeof(why), "more than %u names share one hash", DUP_KEYS + 1);
            dup_stop(f, why);
            return WK_XENTRY;
        }
        f->dup_ci++;
    } else {
        // The counted range's hashes that two or more names have, to dup_list[0, dup_conf).
        uint16_t c = 0;
        for (uint16_t i = 0; i < f->dup_old; i++)
            if (f->dup_cnt[i] >= 2)
                f->dup_list[c++] = f->dup_list[i];
        f->dup_conf = c;
        f->dup_ci = 0;
        if (f->wk == WK_XSCAN && f->dup_names > DUP_RANGE_NAMES)
            f->dup_width = DUP_SPACE * DUP_RANGE_NAMES / f->dup_names;
    }
    if (f->dup_ci < f->dup_conf) {
        f->dup_key = f->dup_occ = f->dup_matched = 0;
        return WK_XNAMES;
    }
    // The range built becomes the counted one, and the next is built.
    memmove(f->dup_list, f->dup_list + f->dup_old, f->dup_new * sizeof(f->dup_list[0]));
    f->dup_old = dup_sort(f->dup_list, f->dup_new);
    f->dup_new = 0;
    memset(f->dup_cnt, 0, sizeof(f->dup_cnt));
    f->dup_plo = f->dup_lo;
    f->dup_phi = f->dup_hi;
    f->dup_lo = f->dup_hi;
    f->dup_hi = DUP_SPACE - f->dup_lo > f->dup_width ? f->dup_lo + f->dup_width : DUP_SPACE;
    memset(f->dup_bits, 0, sizeof(f->dup_bits));
    if (!f->dup_old && f->dup_lo >= DUP_SPACE)
        return WK_XENTRY;
    return WK_XSWEEP;
}

static void xstart_dir(fsck_t *f) {
    frame_t *fr = top(f);
    fr->pos = (dirpos_t){fr->start, 0, 0};
    fr->flags &= (uint16_t)~FR_ENDED;
    xdir_open(f, 0);
    if (f->pass == 1) {
        dup_begin(f, fr);
        f->wk = WK_XSCAN;
    } else {
        f->wk = WK_XENTRY;
    }
}

// Push the directory whose chain (or run) of `nclus` clusters from `start` was just followed;
// it holds f->x_len / 32 entries (the root: all its clusters hold).
static void xpush(fsck_t *f, uint32_t start, uint32_t nclus, bool contig) {
    uint64_t limit = (uint64_t)nclus * f->epc;
    if (f->depth && f->x_len / DIRENT < limit)
        limit = f->x_len / DIRENT;
    bool cut = limit > f->dir_max;
    if (cut) {
        limit = f->dir_max;
        fsck_fix_unread(f->fix);
    }
    if (f->depth == 1) {
        f->root_bitmaps = f->xd.bitmaps;
        f->root_upcases = f->xd.upcases;
        f->root_labels = f->xd.labels;
    }
    f->stack[f->depth++] = (frame_t){.start = start, .nclus = nclus, .path_len = f->path_len,
                                     .flags = (uint16_t)(contig ? FR_CONTIG : 0),
                                     .limit = (uint32_t)limit};
    if (cut && f->pass == 1)
        note_cut(f);
    xstart_dir(f);
}

// Back to the directory being read, after one of its sets.
static void xentry_done(fsck_t *f) {
    path_cut(f, top(f)->path_len);
    f->wk = WK_XENTRY;
}

static void xemit_dir(fsck_t *f) {
    char text[FSCK_EXFAT_TEXT_MAX];
    for (uint32_t bits = f->xd.problems; bits; bits &= bits - 1) {
        fsck_exfat_dir_text(&f->xd, bits & (~bits + 1), text, sizeof(text));
        emit(f, false, "%s: %s", path(f), text);
    }
}

// Pass 1's scan: the set just read.
static void xscan_set(fsck_t *f) {
    const fsck_exfat_set_t *s = &f->xd.set;
    uint32_t p = s->problems;
    if (s->kind == FSCK_EXFAT_FILE) {
        if (s->dir)
            f->res.dirs++;
        else
            f->res.files++;
    } else if (s->kind == FSCK_EXFAT_BITMAP && s->usable && !f->bm_ok
               && !(p & (FSCK_EXFAT_S_FIRST_CLUSTER | FSCK_EXFAT_S_BITMAP_SIZE))) {
        f->bm_ok = true;
        f->bm_first = s->first_cluster;
    } else if (s->kind == FSCK_EXFAT_UPCASE && s->usable && !f->up_ok
               && !(p & (FSCK_EXFAT_S_FIRST_CLUSTER | FSCK_EXFAT_S_UPCASE_SIZE))) {
        f->up_ok = true;
        f->up_first = s->first_cluster;
        f->up_length = (uint32_t)s->length;
        f->up_sum = s->table_checksum;
    }
    bool named = s->kind == FSCK_EXFAT_FILE && s->name_have;
    if (named)
        xpath_add(f, s);
    char text[FSCK_EXFAT_TEXT_MAX];
    for (uint32_t bits = p; bits; bits &= bits - 1) {
        fsck_exfat_set_text(s, bits & (~bits + 1), text, sizeof(text));
        emit(f, false, "%s: %s", path(f), text);
    }
    uint32_t h;
    if (dup_hash(f, s, &h)) {
        f->dup_names++;
        dup_add(f, h);
    }
    path_cut(f, top(f)->path_len);
}

// The top directory's next entry through the reader (or its end): the reader's answer, or 0
// with *r set when there is nothing to answer yet (R_YIELD, R_FAIL).
static uint32_t xfeed(fsck_t *f, int *r) {
    frame_t *fr = top(f);
    const uint8_t *e;
    *r = xdir_get(f, fr, &fr->pos, f->dirbuf, &f->dir_lba, &e);
    if (*r == R_END) {
        *r = R_OK;
        fr->flags |= FR_ENDED;
        return fsck_exfat_dir_end(&f->xd);
    }
    if (*r != R_OK)
        return 0;
    uint32_t a = fsck_exfat_entry(&f->xd, e);
    if (!(a & FSCK_EXFAT_AGAIN))                // else the same entry goes in again
        fr->pos.ord++;
    if (a & FSCK_EXFAT_END) {
        fr->flags |= FR_ENDED;
        a |= fsck_exfat_dir_end(&f->xd);
    }
    return a;
}

// The top directory from its start again, for the walk state `wk`.
static void xrestart(fsck_t *f, uint8_t wk) {
    top(f)->pos = (dirpos_t){top(f)->start, 0, 0};
    top(f)->flags &= (uint16_t)~FR_ENDED;
    xdir_open(f, 0);
    f->dup_from = f->reads;
    f->wk = wk;
}

// The repeated-name check's next read of the directory, or (none left) its entries.
static void dup_next(fsck_t *f) {
    uint8_t wk = dup_after_read(f);
    if (wk == WK_XSWEEP || wk == WK_XNAMES)
        f->res.dup_rereads++;
    xrestart(f, wk == WK_XSWEEP || wk == WK_XNAMES ? wk : WK_XENTRY);
}

// Pass 1: every entry of the directory, for its problems.
static int wk_xscan(fsck_t *f) {
    for (;;) {
        if (top(f)->flags & FR_ENDED) {          // then the repeats, then its entries
            dup_next(f);
            return R_OK;
        }
        int r;
        uint32_t a = xfeed(f, &r);
        if (r != R_OK)
            return r;
        if (a & FSCK_EXFAT_DIR)
            xemit_dir(f);
        if (a & FSCK_EXFAT_SET)
            xscan_set(f);
    }
}

// Pass 1, after the scan: one more read of the directory for the repeated-name check, building
// the next range of hashes and counting the last one's candidates (WK_XSWEEP) or comparing the
// names of a hash counted twice (WK_XNAMES).
static int wk_xdup(fsck_t *f) {
    for (;;) {
        if (top(f)->flags & FR_ENDED) {
            f->dup_used += f->reads - f->dup_from;
            dup_next(f);
            return R_OK;
        }
        // Counted in reads, not calls, so the limit falls in the same place whatever the budget.
        if (f->dup_used + (f->reads - f->dup_from) > f->dup_max) {
            f->dup_used += f->reads - f->dup_from;
            dup_stop_cap(f);
            xrestart(f, WK_XENTRY);
            return R_OK;
        }
        int r;
        uint32_t a = xfeed(f, &r);
        if (r != R_OK)
            return r;
        uint32_t h;
        if ((a & FSCK_EXFAT_SET) && dup_hash(f, &f->xd.set, &h)) {
            if (f->wk == WK_XSWEEP)
                dup_add(f, h);
            else if (h == f->dup_list[f->dup_ci])
                dup_name(f, &f->xd.set);
        }
    }
}

// Mark the NoFatChain run of `n` clusters from `first` (the set's path is on the path). False
// when the walk had to stop.
static bool xmark_run(fsck_t *f, uint32_t first, uint32_t n) {
    if (n > f->steps_max - f->steps) {
        stop_walk(f);
        return false;
    }
    f->steps += n;
    uint32_t last = first + n - 1, cross = 0;
    bool last_hit = in_window(f, last) && marked(f, last);
    f->res.cross_linked += fsck_window_mark_run(f->win, f->win_lo, f->win_hi - f->win_lo, first,
                                                n, &cross);
    if (last_hit) {
        f->x_cross_lines = true;
        emit(f, false, "%s: cross-linked with an earlier entry (at cluster %" PRIu32 ")", path(f),
             last);
    }
    return true;
}

// A directory's set (usable, with clusters): its clusters, then its entries. True when the
// walk moved on to another state.
static bool xenter_dir(fsck_t *f, const fsck_exfat_set_t *s) {
    int anc = on_stack(f, s->first_cluster);
    if (anc >= 0) {
        if (f->pass == 1) {
            uint16_t alen = f->stack[anc].path_len;
            emit(f, false, "%s: directory loops back to %.*s", path(f), alen ? (int)alen : 1,
                 alen ? f->path : "/");
        }
        path_cut(f, top(f)->path_len);
        return false;
    }
    bool deep = f->depth >= FSCK_DEPTH_MAX;
    if (deep)
        fsck_fix_unread(f->fix);
    if (deep && f->pass == 1)
        emit(f, false, "%s: nested more than %d levels deep: not read", path(f),
             FSCK_DEPTH_MAX - 1);
    f->x_len = s->length;
    if (s->no_fat_chain) {
        if (!xmark_run(f, s->first_cluster, s->run_clusters))
            return true;
        if (deep) {
            path_cut(f, top(f)->path_len);
            return false;
        }
        xpush(f, s->first_cluster, s->run_clusters, true);
        return true;
    }
    chain_start(f, s->first_cluster, s->clusters);
    f->x_enter = !deep;
    f->x_sized = !(s->problems & FSCK_EXFAT_S_TOO_BIG);
    f->wk = WK_XCHAIN;
    return true;
}

// A file of size 0 whose first cluster is still set (and in range): FatFs's f_write at offset 0
// writes into that cluster without asking the bitmap, and a FAT-chained one's later clusters
// (its f_write, its f_unlink) follow the FAT from there. So its clusters are the entry's, not
// lost: freeing them would let another file take them while the entry still points there
// (#983). A NoFatChain one owns its first cluster (FatFs takes the next from the bitmap). The
// entry is never changed (docs/files.md): it is reported, and counted in empty_chains.
static bool xempty_chain(const fsck_t *f, const fsck_exfat_set_t *s) {
    return s->kind == FSCK_EXFAT_FILE && !s->dir && !s->length && s->first_cluster >= 2
           && s->first_cluster <= f->count + 1;
}

// xentry_set() for xempty_chain()'s files. True when the walk moved on.
static bool xentry_empty(fsck_t *f, const fsck_exfat_set_t *s) {
    if (s->no_fat_chain) {
        if (f->pass == 1)
            (void)fsck_fix_trim(f->fix, 0, 1);  // need 0: counted, never trimmed
        if (!xmark_run(f, s->first_cluster, 1))
            return true;
        path_cut(f, top(f)->path_len);
        return false;
    }
    f->x_len = 0;
    f->x_enter = false;
    f->x_sized = true;
    chain_start(f, s->first_cluster, 0);
    f->wk = WK_XCHAIN;
    return true;
}

// Every pass: the clusters of the set just read. True when the walk moved on.
static bool xentry_set(fsck_t *f) {
    const fsck_exfat_set_t *s = &f->xd.set;
    if (s->usable && xempty_chain(f, s)) {
        xpath_add(f, s);
        return xentry_empty(f, s);
    }
    if (!s->usable || (s->problems & FSCK_EXFAT_S_FIRST_CLUSTER) || !s->length
            || s->kind == FSCK_EXFAT_LABEL)
        return false;
    xpath_add(f, s);
    if (s->kind == FSCK_EXFAT_FILE && s->dir)
        return xenter_dir(f, s);
    if (s->no_fat_chain) {
        if (f->pass == 1 && !f->res.max_fragments && s->run_clusters)
            f->res.max_fragments = 1;           // one run: a single fragment (#694)
        if (!xmark_run(f, s->first_cluster, s->run_clusters))
            return true;
        path_cut(f, top(f)->path_len);
        return false;
    }
    f->x_len = s->length;
    f->x_enter = false;
    f->x_sized = !(s->problems & FSCK_EXFAT_S_TOO_BIG);
    chain_start(f, s->first_cluster, s->clusters);
    f->wk = WK_XCHAIN;
    return true;
}

// Every pass: the clusters of every set, entering directories.
static int wk_xentry(fsck_t *f) {
    for (;;) {
        if (top(f)->flags & FR_ENDED) {
            f->wk = WK_XPOP;
            return R_OK;
        }
        int r;
        uint32_t a = xfeed(f, &r);
        if (r != R_OK)
            return r;
        if ((a & FSCK_EXFAT_SET) && xentry_set(f))
            return R_OK;
    }
}

// Pass 1: a set's size against its chain (one that ended properly).
static void xreport_size(fsck_t *f, uint64_t size, uint32_t n) {
    uint64_t need = size ? (size - 1) / f->cbytes + 1 : 0;
    if (n > need)
        f->res.long_chains++;
    if (need != n)
        emit(f, n > need, "%s: %" PRIu64 " %s for %" PRIu64 " bytes, chain has %" PRIu32,
             path(f), need, need == 1 ? "cluster" : "clusters", size, n);
}

// A FAT chain: the root's, or a set's.
static int wk_xchain(fsck_t *f) {
    int r = chain_run(f);
    if (r != R_OK)
        return r;
    const chain_t *ch = &f->ch;
    if (ch->status == CH_STOPPED) {
        stop_walk(f);
        return R_OK;
    }
    // FatFs reads the cluster a chain breaks on, which isn't counted: its bit mustn't be freed.
    if (ch->status == CH_FREE || ch->status == CH_BAD || (f->x_enter && ch->status == CH_LOOP))
        fsck_fix_unread(f->fix);
    // Repair trims a file's FAT chain (the set being followed is still in the reader).
    if (f->pass == 1 && ch->status == CH_EOC && f->depth && f->x_sized
            && f->xd.set.kind == FSCK_EXFAT_FILE && !f->xd.set.dir
            && (r = fix_trim(f, f->x_len)) != R_OK)
        return r;
    if (f->pass == 1) {
        report_chain(f);
        // A size-0 file's chain (xempty_chain()): its set's "size 0 but first cluster" says it.
        if (ch->status == CH_EOC && f->depth && f->x_sized && f->x_len)
            xreport_size(f, f->x_len, ch->n);
        if (f->depth && f->xd.set.kind == FSCK_EXFAT_FILE && !f->xd.set.dir) {
            f->res.fat_chained++;
            count_fragments(f);
        }
    }
    report_cross_link(f);
    // A subdirectory's chain longer than its DataLength: FatFs reads a FAT-chained directory along
    // its chain to the end, but the walk reads DataLength / 32 entries (xpush()), so entries past
    // it aren't seen and what they hold would look lost: nothing is freed (#921).
    if (f->x_enter && f->depth && f->x_sized && ch->status == CH_EOC &&
            ch->n > (f->x_len ? (f->x_len - 1) / f->cbytes + 1 : 0)) {
        fsck_fix_unread(f->fix);
        if (f->pass == 1)
            emit(f, true, "%s: its chain goes on past its size: entries there aren't checked, "
                 "and nothing is freed", path(f));
    }
    if (f->x_enter && ch->status != CH_LOOP && ch->status != CH_START_RANGE && ch->n) {
        xpush(f, ch->start, ch->n, false);
        return R_OK;
    }
    if (!f->depth)
        f->wk = WK_END;                         // the root can't be read
    else
        xentry_done(f);
    return R_OK;
}

static void xroot(fsck_t *f) {
    path_cut(f, 0);
    f->depth = 0;
    if (f->pass == 1)
        f->res.dirs++;
    chain_start(f, f->root, f->dir_expected);
    f->x_enter = true;
    f->x_sized = false;
    f->wk = WK_XCHAIN;
}

static void xpop(fsck_t *f) {
    f->depth--;
    if (!f->depth) {
        f->wk = WK_END;
        return;
    }
    xdir_open(f, top(f)->pos.ord);
    xentry_done(f);
}

// The walk of one pass. R_END when it is over.
static int walk(fsck_t *f) {
    for (;;) {
        int r = R_OK;
        switch (f->wk) {
        case WK_ROOT:
            xroot(f);
            break;
        case WK_XSCAN:
            r = wk_xscan(f);
            break;
        case WK_XSWEEP:
        case WK_XNAMES:
            r = wk_xdup(f);
            break;
        case WK_XENTRY:
            r = wk_xentry(f);
            break;
        case WK_XCHAIN:
            r = wk_xchain(f);
            break;
        case WK_XPOP:
            xpop(f);
            break;
        case WK_END:
            return R_END;
        }
        if (r != R_OK)
            return r;
    }
}

// --- passes ---------------------------------------------------------------------------------

static void st_pass(fsck_t *f) {
    f->pass++;
    f->res.pass = f->pass;
    uint64_t lo = 2 + (uint64_t)(f->pass - 1) * f->win_bits, hi = lo + f->win_bits;
    if (hi > (uint64_t)f->count + 2)
        hi = (uint64_t)f->count + 2;
    f->win_lo = (uint32_t)lo;
    f->win_hi = (uint32_t)hi;
    memset(f->win, 0, (f->win_hi - f->win_lo + 7) / 8);
    f->steps = 0;
    f->wk = WK_ROOT;
    f->dir_lba = f->aux_lba = NO_LBA;
    f->state = ST_WALK;
}

static void lost_flush(fsck_t *f) {
    if (!f->run_len)
        return;
    char size[40];
    fmt_size(size, sizeof(size), (uint64_t)f->run_len * f->cbytes);
    f->res.lost_clusters += f->run_len;
    if (f->run_len == 1)
        emit(f, false, "lost: cluster %" PRIu32 " (%s)", f->run_start, size);
    else
        emit(f, false, "lost: clusters %" PRIu32 "-%" PRIu32 " (%s)", f->run_start,
             f->run_start + f->run_len - 1, size);
    f->run_len = 0;
}

// --- exFAT: the boot region, the bitmap, the up-case table ----------------------------------

static uint32_t upcase_subset(uint32_t c) {
    return c < 0x10000 ? fsck_upcase((uint16_t)c) : c;
}

// The exFAT boot sector (in aux), refused for what mount_volume() refuses (fsck_exfat_vbr()).
static int st_xbpb(fsck_t *f) {
    f->res.kind = FSCK_KIND_EXFAT;
    const fsck_exfat_geom_t *g = &f->geom;
    // Bounded by the partition, not just the device (#558).
    const char *why = fsck_exfat_vbr(f->aux, f->vol_lba, f->part_end, &f->geom);
    if (why && f->part_end < f->io.sectors && !strcmp(why, "volume larger than the device"))
        why = "volume larger than its partition";
    if (why) {
        refuse(f, why);
        return R_OK;
    }
    f->count = g->clusters;
    f->root = g->root_cluster;
    f->csize = g->cluster_sectors;
    f->cbytes = g->cluster_bytes;
    f->epc = f->csize * ENTRIES_PER_SEC;
    f->fat_lba = f->vol_lba + g->fat_offset;
    f->data_lba = f->vol_lba + g->heap_offset;
    f->dir_max = DIR_ENTRIES_MAX_EX;
    f->dir_expected = (uint32_t)((uint64_t)DIR_ENTRIES_MAX_EX * DIRENT / f->cbytes);
    uint64_t steps = 4 * (uint64_t)f->count + 64;
    f->steps_max = steps > UINT32_MAX ? UINT32_MAX : (uint32_t)steps;
    f->res.volume_sectors = g->volume_sectors;
    f->res.clusters = f->count;
    f->res.cluster_bytes = f->cbytes;
    f->res.passes = (f->count - 1) / f->win_bits + 1;
    fsck_fix_volume(f->fix, FSCK_KIND_EXFAT, f->fat_lba, f->vol_lba + g->volume_sectors,
                    &f->res.passes);
    // VolumeFlags: only what another system left behind.
    if (g->volume_flags & FSCK_EXFAT_FLAG_DIRTY) {
        f->res.dirty = true;
        emit(f, true, "the volume is flagged dirty (not unmounted cleanly)");
    }
    if (g->volume_flags & 0x0004u)
        emit(f, true, "the volume is flagged as having had a disk error");
    fsck_exfat_boot_init(&f->xb.boot);
    f->vf_i = 0;
    f->state = ST_XBOOT;
    return R_OK;
}

// Pass 1's first: the main and backup boot regions, sectors 0-23.
static int st_xboot(fsck_t *f) {
    while (f->vf_i < 24) {
        int r = rd(f, f->vol_lba + f->vf_i, f->dirbuf);
        if (r != R_OK)
            return r;
        fsck_exfat_boot_sector(&f->xb.boot, f->dirbuf);
        f->vf_i++;
    }
    char text[FSCK_EXFAT_TEXT_MAX];
    for (uint32_t bits = fsck_exfat_boot_done(&f->xb.boot); bits; bits &= bits - 1) {
        fsck_exfat_boot_text(&f->xb.boot, bits & (~bits + 1), text, sizeof(text));
        emit(f, false, "%s", text);
    }
    f->state = ST_PASS;
    return R_OK;
}

// The window against the bitmap, from the bitmap sector holding the window's first cluster.
static void xcompare_start(fsck_t *f) {
    f->x_k = (f->win_lo - 2) / BITMAP_PER_SEC;
    f->state = ST_XCOMPARE;
}

static void walk_done(fsck_t *f) {
    if (f->pass == 1) {
        f->x_clus = f->bm_first;
        f->state = ST_XBITMAP;
    } else {
        xcompare_start(f);
    }
}

// Pass 1: mount_volume() reads the bitmap as contiguous from its first cluster and refuses
// the volume unless its FAT chain says so, running on cluster by cluster to 0xFFFFFFFF.
static int st_xbitmap(fsck_t *f) {
    while (f->bm_ok) {
        uint32_t v;
        int r = fat_get(f, f->x_clus, &v);
        if (r != R_OK)
            return r;
        if (v == EXFAT_LAST)
            break;
        if (v != f->x_clus + 1 || v > f->count + 1) {
            emit(f, false, "the allocation bitmap's chain isn't contiguous at cluster %" PRIu32
                 " (FatFs won't mount the volume)", f->x_clus);
            break;
        }
        f->x_clus = v;
    }
    // The sectors the comparison reads must be in the heap.
    uint32_t sectors = (f->count - 1) / BITMAP_PER_SEC + 1;
    if (f->bm_ok && (uint64_t)f->bm_first + (sectors - 1) / f->csize > (uint64_t)f->count + 1)
        f->bm_ok = false;
    if (f->up_ok)
        fsck_exfat_upcase_init(&f->xb.up, f->up_length, f->upcase);
    f->x_clus = f->up_first;
    f->x_sec = 0;
    f->x_next = f->x_cut = false;
    f->state = ST_XUPCASE;
    return R_OK;
}

// Pass 1: the up-case table, a sector at a time along its chain. A chain that ends early was
// reported by the walk; the table is then not judged.
static int st_xupcase(fsck_t *f) {
    while (f->up_ok && !f->x_cut && f->xb.up.fed < f->up_length) {
        if (f->x_next) {
            uint32_t v;
            int r = fat_get(f, f->x_clus, &v);
            if (r != R_OK)
                return r;
            if (v < 2 || v > f->count + 1) {
                f->x_cut = true;
                break;
            }
            f->x_clus = v;
            f->x_next = false;
        }
        int r = rd(f, clus_lba(f, f->x_clus) + f->x_sec, f->aux);
        if (r != R_OK)
            return r;
        fsck_exfat_upcase_feed(&f->xb.up, f->aux, SECTOR);
        if (++f->x_sec == f->csize) {
            f->x_sec = 0;
            f->x_next = true;
        }
    }
    if (f->up_ok && !f->x_cut) {
        char text[FSCK_EXFAT_TEXT_MAX];
        for (uint32_t bits = fsck_exfat_upcase_done(&f->xb.up, f->up_sum); bits;
             bits &= bits - 1) {
            uint32_t bit = bits & (~bits + 1);
            fsck_exfat_upcase_text(&f->xb.up, bit, text, sizeof(text));
            emit(f, bit == FSCK_EXFAT_U_DIFFERS, "%s", text);
        }
    }
    xcompare_start(f);
    return R_OK;
}

static void xrun_line(fsck_t *f, int kind, const fsck_run_t *run) {
    const char *what = kind == FSCK_RUN_LOST ? "lost" : "reached but free";
    if (kind == FSCK_RUN_LOST)
        f->res.lost_clusters += run->count;
    else
        f->res.reached_free += run->count;
    char size[40];
    fmt_size(size, sizeof(size), (uint64_t)run->count * f->cbytes);
    if (run->count == 1)
        emit(f, false, "%s: cluster %" PRIu32 " (%s)", what, run->first, size);
    else
        emit(f, false, "%s: clusters %" PRIu32 "-%" PRIu32 " (%s)", what, run->first,
             run->first + run->count - 1, size);
}

// Every pass: the window against the allocation bitmap's sectors that cover it. Runs go on
// from one sector and one window to the next (fsck_bitcmp_*()).
static int st_xcompare(fsck_t *f) {
    fsck_run_t run;
    int kind;
    while (f->bm_ok) {
        uint64_t first = 2 + (uint64_t)f->x_k * BITMAP_PER_SEC;
        if (first >= f->win_hi)
            break;
        int r = rd(f, clus_lba(f, f->bm_first) + f->x_k, f->aux);
        if (r != R_OK)
            return r;
        uint32_t lo = first > f->win_lo ? (uint32_t)first : f->win_lo;
        uint32_t hi = first + BITMAP_PER_SEC < f->win_hi ? (uint32_t)(first + BITMAP_PER_SEC)
                                                          : f->win_hi;
        fsck_bitcmp_slice(&f->cmp, f->win + (lo - f->win_lo) / 8, f->aux + (lo - first) / 8, lo,
                          hi - lo);
        while ((kind = fsck_bitcmp_next(&f->cmp, &run)))
            xrun_line(f, kind, &run);
        r = fixed(f, fsck_fix_bitmap(f->fix, clus_lba(f, f->bm_first) + f->x_k, f->aux,
                                     (lo - (uint32_t)first) / 8, f->win + (lo - f->win_lo) / 8,
                                     hi - lo));
        if (r != R_OK)
            return r;
        f->x_k++;
    }
    if (f->pass < f->res.passes) {
        f->state = ST_PASS;
        return R_OK;
    }
    if (f->bm_ok) {
        while ((kind = fsck_bitcmp_finish(&f->cmp, &run)))
            xrun_line(f, kind, &run);
        f->res.free_clusters = f->count - f->cmp.used_total;
    }
    f->state = ST_FINISH;
    return R_OK;
}

static void st_finish(fsck_t *f) {
    lost_flush(f);
    fsck_result_t *res = &f->res;
    if (res->cross_linked && !f->x_cross_lines)
        emit(f, false, "%" PRIu32 " %s used by more than one entry", res->cross_linked,
             plural(res->cross_linked, "cluster", "clusters"));
    size_t n;
    if (res->problems)
        n = (size_t)snprintf(res->summary, sizeof(res->summary), "%" PRIu32 " %s", res->problems,
                             plural(res->problems, "problem", "problems"));
    else
        n = (size_t)snprintf(res->summary, sizeof(res->summary), "%s",
                             res->dup_unchecked ? "no problems found" : "no problems");
    if (res->problems && n < sizeof(res->summary)) {
        char size[40];
        fmt_size(size, sizeof(size), (uint64_t)res->lost_clusters * f->cbytes);
        n += (size_t)snprintf(res->summary + n, sizeof(res->summary) - n,
                              "; %s lost, %" PRIu32 " cross-linked", size, res->cross_linked);
    }
    if (res->dirty && n < sizeof(res->summary))
        n += (size_t)snprintf(res->summary + n, sizeof(res->summary) - n,
                              "; volume flagged dirty");
    // Never a bare "no problems" when a directory's repeats weren't all checked (#999).
    if (res->dup_unchecked && n < sizeof(res->summary))
        snprintf(res->summary + n, sizeof(res->summary) - n,
                 "; %" PRIu32 " %s not checked for repeated names", res->dup_unchecked,
                 plural(res->dup_unchecked, "directory", "directories"));
    f->state = ST_DONE;
}

// --- the interface --------------------------------------------------------------------------

size_t fsck_state_size(void) {
    return (sizeof(fsck_t) + 7) & ~(size_t)7;
}

fsck_t *fsck_new(const fsck_io_t *io, void *mem, size_t mem_len) {
    if (!io || !io->read || !io->sectors || !mem)
        return NULL;
    size_t pad = (8 - ((uintptr_t)mem & 7)) & 7;
    if (mem_len < pad + fsck_state_size() + FSCK_WINDOW_MIN)
        return NULL;
    fsck_t *f = (fsck_t *)(void *)((uint8_t *)mem + pad);
    memset(f, 0, sizeof(*f));
    f->io = *io;
    f->win = (uint8_t *)f + fsck_state_size();
    size_t win = mem_len - pad - fsck_state_size();
    if (win > 0x10000000)                       // 2^31 clusters: more than a card has
        win = 0x10000000;
    f->win_bits = (uint32_t)(win * 8);
    f->fat_buf_lba = f->dir_lba = f->aux_lba = NO_LBA;
    f->upcase = io->upcase ? io->upcase : upcase_subset;
    f->state = ST_FIND0;
    return f;
}

int fsck_step(fsck_t *f, uint32_t budget) {
    f->budget = budget ? budget : 1;
    for (;;) {
        int r = R_OK;
        switch (f->state) {
        case ST_FIND0:      r = st_find0(f); break;
        case ST_GPT_HEADER: r = st_gpt_header(f); break;
        case ST_GPT_CRC:    r = st_gpt_crc(f); break;
        case ST_GPT_SCAN:   r = st_gpt_scan(f); break;
        case ST_MBR:        r = st_mbr(f); break;
        case ST_BPB:        r = st_bpb(f); break;
        case ST_PASS:       st_pass(f); break;
        case ST_WALK:
            r = walk(f);
            if (r == R_END) {
                walk_done(f);
                r = R_OK;
            }
            break;
        case ST_FINISH:     st_finish(f); break;
        case ST_XBOOT:      r = st_xboot(f); break;
        case ST_XBITMAP:    r = st_xbitmap(f); break;
        case ST_XUPCASE:    r = st_xupcase(f); break;
        case ST_XCOMPARE:   r = st_xcompare(f); break;
        case ST_DONE:       return FSCK_DONE;
        case ST_FAILED:     return FSCK_FAILED;
        }
        if (r == R_YIELD)
            return FSCK_MORE;
        if (r == R_FAIL && f->state != ST_FAILED)
            fail_read(f);
    }
}

void fsck_set_fix(fsck_t *f, fsck_fix_t *fix) {
    f->fix = fix;
    if (fix)
        fix->budget = &f->budget;
}

const char *fsck_most_fragmented(const fsck_t *f) {
    return f->frag_path;
}

void fsck_fragments_line(const fsck_t *f, char *out, size_t n) {
    const fsck_result_t *r = &f->res;
    size_t len = 0;
    // The path last, so a long one is never what gets cut.
#define ADD(...) do {                                                                       \
        int k_ = snprintf(out + len, n - len, __VA_ARGS__);                                 \
        if (k_ > 0)                                                                         \
            len = len + (size_t)k_ < n ? len + (size_t)k_ : n - 1;                          \
    } while (0)
    if (!n)
        return;
    if (!r->fragmented)
        ADD("fragments: none");
    else
        ADD("fragments: %lu file%s in more than one piece", (unsigned long)r->fragmented,
            r->fragmented == 1 ? "" : "s");
    if (r->kind == FSCK_KIND_EXFAT)
        ADD("; %lu file%s not marked contiguous", (unsigned long)r->fat_chained,
            r->fat_chained == 1 ? "" : "s");
    if (r->fragmented)
        ADD("; the most pieces, %lu: %s", (unsigned long)r->max_fragments, f->frag_path);
#undef ADD
}

const fsck_result_t *fsck_result(const fsck_t *f) {
    return &f->res;
}
