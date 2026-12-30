// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench` (src/files/bench.c) against a card in memory. The volume fixture (a partition table
// and an ext4 volume made and filled through the file layer, in `golden`) is test_trim.c's. The
// fake card takes the bench's raw writes, reads and erases, keeps a log of every range it was
// asked for, and keeps a clock that only its own operations move. Each case checks, against the
// volume's bitmaps read here by other code, that only free blocks inside the region were
// written or erased and that every other byte of the card is as it was, and the rest of
// docs/design/card-jobs.md §10: the histogram, the verify, the stop, `erase`, `whole`, ACMD23's
// hint, the result line.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4_blockdev.h>

#include "ext4_ramdisk.h"
#include "files/bench.h"
#include "files/cardid.h"
#include "files/trim.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define SMALL_BYTES (144u << 20)        // two block groups: 128 MB and 16 MB
#define HEADER_SECTORS 8192u            // an encrypted card's header area (SDCRYPT_OFFSET)
#define BACKUP_SECTOR 4096u             // the header's backup
#define SPB 8u
#define MAX_BLOCKS ((uint32_t)(SMALL_BYTES / 4096u))

// --- the card ----------------------------------------------------------------------------------

static size_t card_cap;
static uint8_t *card;                   // [header][partition table .. gap][partition]
static uint64_t card_sectors;
static uint32_t offset;                 // the header's sectors: 0 (plain) or HEADER_SECTORS
static uint64_t part_start;             // the partition, in sectors of the volume
static uint64_t part_count;
static uint64_t part_bytes = SMALL_BYTES;
static uint8_t *golden;                 // the partition as the file system left it
static ramdisk_t rd;                    // the partition's slice of the card

static uint64_t volume_sectors(void) {
    return card_sectors - offset;
}

static uint8_t *volume_at(uint64_t lba) {
    return card + (uint64_t)(offset + lba) * 512;
}

static uint8_t *part(void) {
    return volume_at(part_start);
}

// A header the layout can't be mistaken for: every sector its own.
static void paint_header(void) {
    for (uint32_t s = 0; s < offset; s++)
        memset(card + (uint64_t)s * 512, (int)((s * 7 + 1) & 0xFF) | 1, 512);
}

static void lay_out(uint32_t header) {
    offset = header;
    card_sectors = offset + EXT4_PART_START + part_bytes / 512 + 64;
    if (card_cap < card_sectors * 512) {
        free(card);
        card = malloc(card_cap = card_sectors * 512);
    }
    if (!card) {
        fprintf(stderr, "test_bench: out of memory\n");
        exit(1);
    }
    memset(card, 0, (size_t)card_sectors * 512);
    paint_header();
    uint64_t start, count;
    if (!ext4_part_table(volume_at(0), volume_sectors(), 0x12345678u, &start, &count)) {
        fprintf(stderr, "test_bench: no partition table\n");
        exit(1);
    }
    part_start = start;
    part_count = count;
    ramdisk_wrap(&rd, part(), part_bytes);
}

// --- the file system's side --------------------------------------------------------------------

static int64_t clock_now = 1700000000;

static fs_time_t now(void) {
    return fs_time_s(clock_now);
}

static fs_ext4_device_t device(void) {
    return (fs_ext4_device_t){
        .bd = &rd.bd,
        .params = &ext4_format_default,
        .bytes = part_bytes,
        .read = ramdisk_shape_read,
        .read_ctx = &rd,
        .now = now,
    };
}

static void attach(void) {
    ramdisk_wrap(&rd, part(), part_bytes);
    fs_ext4_device_t d = device();
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
}

static void mount_or_die(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "test_bench: no mount: %s (%d) %s\n", why.words ? why.words : "", why.code,
                refusal);
        exit(1);
    }
    fs_set_card_owners(FS_OWNERS_OURS);
}

static int fsck(void) {
    if (!ramdisk_have_e2fsck())
        return 0;
    static char out[4096];
    int status = ramdisk_e2fsck(&rd, out, sizeof out);
    if (status != 0)
        fprintf(stderr, "%s: e2fsck -fn says %d:\n%s\n", test_current, status, out);
    return status;
}

// Files: their bytes come from the name's number, so a file is checked without keeping a copy.
typedef struct {
    char path[32];
    uint32_t size, seed;
    bool kept;
} file_t;

static file_t files[48];
static unsigned nfiles;

static void content(uint8_t *buf, uint32_t n, uint32_t seed) {
    uint32_t x = seed * 2654435761u + 1;
    for (uint32_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

static uint8_t scratch[1u << 20];

static fs_err_t put(const char *path, uint32_t size, uint32_t seed) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    for (uint32_t at = 0; at < size && err == FS_OK;) {
        uint32_t n = size - at < sizeof scratch ? size - at : (uint32_t)sizeof scratch;
        content(scratch, n, seed + at);         // distinct per megabyte
        size_t put_n;
        err = fs_write(&f, scratch, n, &put_n);
        if (err == FS_OK && put_n != n)
            err = FS_NOSPC;
        at += n;
    }
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static bool reads_as(const char *path, uint32_t size, uint32_t seed) {
    fs_file_t f;
    if (fs_open(&f, &FS_USER, path, FS_O_READ) != FS_OK)
        return false;
    static uint8_t want[1u << 20];
    bool ok = fs_size(&f) == size;
    for (uint32_t at = 0; at < size && ok;) {
        uint32_t n = size - at < sizeof scratch ? size - at : (uint32_t)sizeof scratch;
        size_t got = 0;
        content(want, n, seed + at);
        ok = fs_read(&f, scratch, n, &got) == FS_OK && got == n && !memcmp(scratch, want, n);
        at += n;
    }
    fs_close(&f);
    return ok;
}

static void add_file(const char *path, uint32_t size) {
    file_t *f = &files[nfiles];
    snprintf(f->path, sizeof f->path, "%s", path);
    f->size = size;
    f->seed = 1000u + nfiles * 77u;
    f->kept = true;
    CHECK_EQ(put(f->path, f->size, f->seed), FS_OK);
    nfiles++;
}

// Files of many sizes in a few directories, then every third one removed, so that the free
// blocks lie in many runs; the last two removals are the ones just before the unmount.
static void populate(void) {
    nfiles = 0;
    CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/a/b"), FS_OK);
    static const uint32_t sizes[] = { 1, 100, 4095, 4096, 4097, 20000, 150000, 700000, 3u << 20,
                                      9u << 20, 12345, 1u << 20, 5u << 20, 33, 262144, 77777 };
    for (unsigned i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof path, "%s/f%u", i % 3 == 0 ? "/a" : i % 3 == 1 ? "/a/b" : "", i);
        add_file(path, sizes[i]);
    }
    for (unsigned i = 0; i < 16; i += 3) {
        CHECK_EQ(fs_remove(&FS_USER, files[i].path), FS_OK);
        files[i].kept = false;
    }
    for (unsigned i = 0; i < 16; i++) {          // a directory with many names, a few removed
        char path[32];
        snprintf(path, sizeof path, "/a/n%u", i);
        add_file(path, 10);
    }
    CHECK_EQ(fs_remove(&FS_USER, files[17].path), FS_OK);
    files[17].kept = false;
}

static void verify_files(void) {
    for (unsigned i = 0; i < nfiles; i++) {
        if (files[i].kept) {
            test_checks++;
            if (!reads_as(files[i].path, files[i].size, files[i].seed)) {
                test_failures++;
                fprintf(stderr, "%s: %s differs\n", test_current, files[i].path);
            }
        } else {
            fs_stat_t st;
            CHECK(fs_stat(&FS_USER, files[i].path, &st) != FS_OK);
        }
    }
}

// Writes after a trim: new files over what was freed (and was erased), a short write whose
// block's rest must read as nothing, a file extended past its end (a gap of zeros), a growing
// directory.
static void write_after(void) {
    CHECK_EQ(put("/new-big", 6u << 20, 4242), FS_OK);
    CHECK_EQ(put("/new-small", 300, 4343), FS_OK);
    CHECK(reads_as("/new-small", 300, 4343));
    CHECK(reads_as("/new-big", 6u << 20, 4242));
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/gap", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_seek(&f, 100000), FS_OK);
    CHECK_EQ(fs_write(&f, "y", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_USER, "/gap", FS_O_READ), FS_OK);
    static uint8_t got[100001];
    size_t r = 0;
    CHECK_EQ(fs_read(&f, got, sizeof got, &r), FS_OK);
    CHECK_EQ(r, 100001);
    bool zeros = true;
    for (unsigned i = 1; i < 100000; i++)
        zeros = zeros && got[i] == 0;
    CHECK(zeros && got[0] == 'x' && got[100000] == 'y');
    fs_close(&f);
    CHECK_EQ(fs_mkdir(&FS_USER, "/many"), FS_OK);
    for (unsigned i = 0; i < 300; i++) {
        char p[40];
        snprintf(p, sizeof p, "/many/file-with-a-long-name-%u", i);
        if (put(p, 1, i) != FS_OK) {
            CHECK(false);
            break;
        }
    }
}

// The card as the file system will find it, mounted and unmounted cleanly.
static void mount_checks_and_writes(void) {
    attach();
    mount_or_die();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    verify_files();
    write_after();
    verify_files();
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Made once, then copied for each case: the volume as it was left, in `golden`.
static void make_volume(void) {
    lay_out(0);
    attach();
    fs_why_t why = { 0 };
    if (fs_format(NULL, 0, &why) != FS_OK) {
        fprintf(stderr, "test_bench: format: %s (%d)\n", why.words, why.code);
        exit(1);
    }
    mount_or_die();
    populate();
    fs_unmount();                       // clean: the journal stopped, nothing left to replay
    CHECK_EQ(fsck(), 0);
    golden = malloc(part_bytes);
    if (!golden)
        exit(1);
    memcpy(golden, part(), part_bytes);
    fs_unmount();
}

// A fresh card with `header` sectors before the volume and the golden partition in it.
static void fresh(uint32_t header) {
    lay_out(header);
    memcpy(part(), golden, part_bytes);
    attach();
}

// --- the volume's bitmaps, read here ---------------------------------------------------------

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

// free_map[b]: block b is free in the volume's on-card bitmaps (groups left BLOCK_UNINIT: not).
static uint8_t free_map[MAX_BLOCKS];
static unsigned free_blocks;

static void read_bitmaps(const uint8_t *p) {
    memset(free_map, 0, sizeof free_map);
    free_blocks = 0;
    uint32_t blocks = le32(p + 1024 + 4), per = le32(p + 1024 + 0x20);
    uint32_t groups = (blocks + per - 1) / per;
    for (uint32_t g = 0; g < groups; g++) {
        const uint8_t *d = p + 4096 + g * 32;
        if (le16(d + 0x12) & 0x2)
            continue;
        const uint8_t *bm = p + (uint64_t)le32(d) * 4096;
        for (uint32_t i = 0; i < per && g * per + i < blocks; i++)
            if (!((bm[i >> 3] >> (i & 7)) & 1)) {
                free_map[g * per + i] = 1;
                free_blocks++;
            }
    }
}

// --- the fake card ---------------------------------------------------------------------------

static struct {
    uint64_t t;                         // the clock: only the card's operations move it, in us
    uint32_t write_us, read_us, sector_us, erase_us, sync_us;   // what each costs
    unsigned write_calls, read_calls, sync_calls, erase_calls;
    unsigned stop_after;                // the stop is asked after this many reads and writes
    unsigned fail_writes_from;          // writes numbered from this (1-based) fail
    unsigned corrupt_read_at;           // this read (1-based) comes back with one bit flipped
    unsigned abort_erase_at;            // this erase (1-based) says ABORT; later ones are counted
    unsigned erases_after_abort;
    unsigned fail_erases;               // every erase fails
    bool aborted;
    uint64_t lo, hi, erase_hi;          // the region, in card sectors: the writes' room; the erase's
    unsigned outside;                   // writes, reads or erases outside the room
    unsigned in_use;                    // sectors written or erased that the volume uses
    uint32_t hint;                      // the ACMD23 hint now
    unsigned hints[64], nhints;         // each non-zero hint set, in order
    unsigned hinted_writes;             // write calls made while a hint was set
    unsigned hint_calls;                // calls of the hint hook
    unsigned erase_first_write;         // the erase calls made before the first write
    bool wrote;
    unsigned wr_calls_in_pattern[BENCH_PATTERNS];
} fake;

static uint8_t *wrote_flag, *erased_flag;       // a byte a card sector
static size_t flags_cap;

static void reset_flags(void) {
    if (flags_cap < card_sectors) {
        free(wrote_flag);
        free(erased_flag);
        wrote_flag = malloc(flags_cap = card_sectors);
        erased_flag = malloc(card_sectors);
        if (!wrote_flag || !erased_flag)
            exit(1);
    }
    memset(wrote_flag, 0, card_sectors);
    memset(erased_flag, 0, card_sectors);
}

// Is the card's sector one of the volume's free blocks?
static bool sector_free(uint64_t c) {
    if (c < offset)
        return false;
    uint64_t v = c - offset;
    if (v < part_start || v >= part_start + part_count)
        return false;
    uint64_t blk = (v - part_start) / SPB;
    return blk < MAX_BLOCKS && free_map[blk];
}

static bool whole_mode;                 // the bench is `whole`: every sector from 8192 on is free

static void touched(uint64_t lba, uint32_t n, uint8_t *flag, uint64_t room_hi) {
    for (uint64_t c = lba; c < lba + n; c++) {
        if (c < fake.lo || c >= room_hi)
            fake.outside++;
        if (!whole_mode && !sector_free(c))
            fake.in_use++;
        if (c < card_sectors)
            flag[c] = 1;
    }
}

static bool f_write(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf) {
    (void)ctx;
    fake.write_calls++;
    if (fake.hint)
        fake.hinted_writes++;
    fake.t += fake.write_us + (uint64_t)n * fake.sector_us;
    fake.wrote = true;
    if (fake.fail_writes_from && fake.write_calls >= fake.fail_writes_from)
        return false;
    if (lba + n > card_sectors) {
        fake.outside++;
        return false;
    }
    touched(lba, n, wrote_flag, fake.hi);
    memcpy(card + lba * 512, buf, (size_t)n * 512);
    return true;
}

static bool f_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    fake.read_calls++;
    fake.t += fake.read_us + (uint64_t)n * fake.sector_us;
    if (lba + n > card_sectors) {
        fake.outside++;
        return false;
    }
    if (lba < fake.lo || lba + n > fake.hi)
        fake.outside++;
    memcpy(buf, card + lba * 512, (size_t)n * 512);
    if (fake.corrupt_read_at && fake.read_calls == fake.corrupt_read_at)
        buf[n * 512 / 2] ^= 0x10;
    return true;
}

static bool f_sync(void *ctx) {
    (void)ctx;
    fake.sync_calls++;
    fake.t += fake.sync_us;
    return true;
}

static trim_erase_t f_erase(void *ctx, uint64_t lba, uint32_t n) {
    (void)ctx;
    if (fake.aborted)
        fake.erases_after_abort++;
    fake.erase_calls++;
    if (!fake.wrote)
        fake.erase_first_write++;
    fake.t += fake.erase_us;
    if (fake.abort_erase_at && fake.erase_calls == fake.abort_erase_at) {
        fake.aborted = true;
        return TRIM_ERASE_ABORT;
    }
    if (fake.fail_erases)
        return TRIM_ERASE_FAILED;
    uint64_t c = lba + offset;
    if (c + n > card_sectors) {
        fake.outside++;
        return TRIM_ERASE_FAILED;
    }
    touched(c, n, erased_flag, fake.erase_hi);
    memset(card + c * 512, 0xFF, (size_t)n * 512);
    return TRIM_ERASE_OK;
}

static void f_hint(void *ctx, uint32_t blocks) {
    (void)ctx;
    fake.hint_calls++;
    fake.hint = blocks;
    if (blocks && fake.nhints < 64)
        fake.hints[fake.nhints++] = blocks;
}

static uint64_t f_now(void *ctx) {
    (void)ctx;
    return fake.t;
}

static bool f_stop(void *ctx) {
    (void)ctx;
    return fake.stop_after && fake.write_calls + fake.read_calls >= fake.stop_after;
}

static unsigned rows;
static char last_row[200];
static uint64_t last_progress;

static void f_line(void *ctx, const char *text) {
    (void)ctx;
    rows++;
    snprintf(last_row, sizeof last_row, "%s", text);
}

static void f_progress(void *ctx, uint64_t done) {
    (void)ctx;
    last_progress = done;
}

// The volume's sectors for the trim's reading: through the card, as the hold's read is.
static bool f_vol_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    if (lba > volume_sectors() || n > volume_sectors() - lba)
        return false;
    memcpy(buf, volume_at(lba), (size_t)n * 512);
    return true;
}

static uint8_t work_buf[BENCH_BUF_BYTES] __attribute__((aligned(4)));

static void setup_bench(bench_t *b, uint32_t align, uint32_t chunk) {
    memset(b, 0, sizeof *b);
    memset(&fake, 0, sizeof fake);
    fake.write_us = 100;
    fake.read_us = 80;
    fake.sector_us = 10;
    fake.erase_us = 5000;
    fake.sync_us = 50;
    rows = 0;
    last_progress = 0;
    reset_flags();
    whole_mode = false;
    b->write = f_write;
    b->read = f_read;
    b->sync = f_sync;
    b->erase = f_erase;
    b->pre_erase = f_hint;
    b->now_us = f_now;
    b->stop = f_stop;
    b->progress = f_progress;
    b->line = f_line;
    b->buf = work_buf;
    b->card_offset = offset;
    b->align = align;
    b->chunk = chunk;
    b->seed = 0x1234567u;
    b->card_sectors = card_sectors;
    b->khz = 25000;
    b->fw = "0123456789ab";
    b->encrypted = offset != 0;
    for (unsigned i = 0; i < 16; i++)
        b->cid[i] = (uint8_t)(i * 17 + 3);
}

static void set_room(const bench_t *b) {
    fake.lo = (uint64_t)b->region_first + b->card_offset;
    fake.hi = fake.lo + b->region_len;
    fake.erase_hi = fake.lo + (b->erase_len ? b->erase_len : b->region_len);
}

// The free map of the card now, as the bench's region is picked from it (what sd_bench.c does).
static bool pick_region(bench_t *b, uint64_t want, trim_t *t) {
    memset(t, 0, sizeof *t);
    t->read = f_vol_read;
    t->buf = work_buf;
    t->volume_sectors = volume_sectors();
    t->card_offset = offset;
    t->align = b->align;
    t->chunk = b->chunk;
    if (trim_check(t) != TRIM_OK || trim_survey(t) != TRIM_OK) {
        fprintf(stderr, "%s: trim: %s\n", test_current, t->why);
        return false;
    }
    bool ok = bench_region(b, want, t->best_first, t->best_n, t->big_first, t->big_n);
    set_room(b);
    return ok;
}

// What a run did, against the card as it was (`before`, the whole card) and the free map:
// every write, read and erase lay in the region (the erase: its unit-covering span), on free
// blocks only; every sector outside what was touched is as it was; every sector written was
// erased again when the cleanup could.
static void check_image(const bench_t *b, const uint8_t *was, bool cleaned) {
    CHECK_EQ(fake.outside, 0);
    CHECK_EQ(fake.in_use, 0);
    unsigned changed = 0, written_left = 0;
    for (uint64_t c = 0; c < card_sectors; c++) {
        bool w = wrote_flag[c], e = erased_flag[c];
        const uint8_t *now_p = card + c * 512;
        if (!w && !e)
            changed += memcmp(now_p, was + c * 512, 512) != 0;
        else if (w && cleaned) {
            for (unsigned i = 0; i < 512; i++)
                if (now_p[i] != 0xFF) {
                    written_left++;
                    break;
                }
        }
    }
    CHECK_EQ(changed, 0);
    CHECK_EQ(written_left, 0);
    (void)b;
}

static size_t before_cap;
static uint8_t *before;

static void snapshot(void) {
    if (before_cap < (size_t)card_sectors * 512) {
        free(before);
        before = malloc(before_cap = (size_t)card_sectors * 512);
    }
    if (!before)
        exit(1);
    memcpy(before, card, (size_t)card_sectors * 512);
}

static unsigned calls_of(const bench_t *b, unsigned i) {
    const bench_pattern_t *p = &bench_patterns[i];
    uint32_t per = p->cmd_sectors < BENCH_CALL_SECTORS ? 1u : p->cmd_sectors / BENCH_CALL_SECTORS;
    return b->res[i].ncmds * per;
}

#define REGION_SECTORS 8192u            // 4 MB: every pattern runs, a little

// A fresh card with `header` sectors before the volume, the bench on its free blocks.
static void bench_free(bench_t *b, trim_t *t, uint32_t header, uint32_t align, uint32_t chunk,
                       uint64_t want, bool erase_first) {
    fresh(header);
    snapshot();
    read_bitmaps(part());
    setup_bench(b, align, chunk);
    b->erase_first = erase_first;
    CHECK(pick_region(b, want, t));
}

// --- the histogram -----------------------------------------------------------------------------

TEST(the_percentiles_are_right_on_known_inputs) {
    bench_hist_t h;
    bench_hist_clear(&h);
    CHECK_EQ(bench_hist_pct(&h, 500), 0);
    // Under 8 us each value has its own bucket: exact.
    for (unsigned v = 1; v <= 7; v++)
        bench_hist_add(&h, v);
    CHECK_EQ(bench_hist_pct(&h, 500), 4);
    CHECK_EQ(bench_hist_pct(&h, 990), 7);
    CHECK_EQ(bench_hist_pct(&h, 1), 1);
    CHECK_EQ(h.max_us, 7);
    // 1 to 1000 us once each: the median 500, p99 990, p99.9 999, each within a bucket's 12.5%.
    bench_hist_clear(&h);
    for (unsigned v = 1; v <= 1000; v++)
        bench_hist_add(&h, v);
    CHECK_EQ(h.n, 1000);
    unsigned p50 = bench_hist_pct(&h, 500), p99 = bench_hist_pct(&h, 990),
             p999 = bench_hist_pct(&h, 999);
    CHECK(p50 >= 500 && p50 <= 500 + 500 / 8);
    CHECK(p99 >= 990 && p99 <= 1000);          // never past the largest value seen
    CHECK(p999 >= 999 && p999 <= 1000);
    CHECK_EQ(h.max_us, 1000);
    // 999 commands of 100 us and one stall of 5 s: the stall is the worst, and past the p99.9
    // (999 of 1000 samples), so it shows only in the maximum.
    bench_hist_clear(&h);
    for (unsigned i = 0; i < 999; i++)
        bench_hist_add(&h, 100);
    bench_hist_add(&h, 5000000);
    CHECK(bench_hist_pct(&h, 500) >= 100 && bench_hist_pct(&h, 500) <= 112);
    CHECK(bench_hist_pct(&h, 990) <= 112);
    CHECK(bench_hist_pct(&h, 999) <= 112);
    CHECK_EQ(bench_hist_pct(&h, 1000), 5000000);
    CHECK_EQ(h.max_us, 5000000);
    // A second stall: the p99.9 is then the stall (2 of 1000 over it).
    bench_hist_add(&h, 5000000);
    CHECK(bench_hist_pct(&h, 999) >= 5000000 - 5000000 / 8);
    // One value: every percentile is it, exactly.
    bench_hist_clear(&h);
    bench_hist_add(&h, 12345);
    CHECK_EQ(bench_hist_pct(&h, 500), 12345);
    CHECK_EQ(bench_hist_pct(&h, 999), 12345);
}

TEST(a_bucket_is_never_more_than_an_eighth_wide_and_holds_its_value) {
    bench_hist_t h;
    for (uint32_t v = 0; v < 300000; v += (v < 4096 ? 1 : 37)) {
        bench_hist_clear(&h);
        bench_hist_add(&h, v);
        bench_hist_add(&h, 4000000000u);       // clamped: the other end
        uint32_t top = bench_hist_pct(&h, 500);    // the first sample's bucket's top
        CHECK(top >= v);
        CHECK(top <= v + v / 8 + 1);
        if (test_failures)
            return;
    }
    // Longer than the table takes is the table's top, and says so as the maximum.
    bench_hist_clear(&h);
    bench_hist_add(&h, (uint64_t)1 << 40);
    CHECK_EQ(h.max_us, BENCH_HIST_TOP);
    CHECK_EQ(bench_hist_pct(&h, 999), BENCH_HIST_TOP);
    // The memory is fixed: 200 buckets.
    CHECK(sizeof(bench_hist_t) <= 4 * BENCH_BUCKETS + 8);
}

TEST(the_data_comes_from_the_seed_and_the_sector_and_a_wrong_sector_is_found) {
    static uint8_t a[4096], c[4096];
    bench_fill(a, 1000, 8, 77);
    uint64_t bad_at = 0;
    CHECK_EQ(bench_check(a, 1000, 8, 77, &bad_at), 0);
    // Written as one call and checked as two, or the other way: the same bytes.
    bench_fill(c, 1000, 3, 77);
    bench_fill(c + 3 * 512, 1003, 5, 77);
    CHECK_EQ(memcmp(a, c, sizeof a), 0);
    // Another seed, another sector: different data; a sector of one place isn't another's.
    bench_fill(c, 1000, 8, 78);
    CHECK_EQ(bench_check(c, 1000, 8, 77, &bad_at), 8);
    CHECK_EQ(bench_check(a + 512, 1000, 7, 77, &bad_at), 7);
    CHECK_EQ(bad_at, 1000);
    // One bit in one sector: that sector, and where.
    a[5 * 512 + 100] ^= 1;
    CHECK_EQ(bench_check(a, 1000, 8, 77, &bad_at), 1);
    CHECK_EQ(bad_at, 1005);
    // Zeros and 0xFF (what an erase leaves) are never the data.
    memset(c, 0, sizeof c);
    CHECK_EQ(bench_check(c, 0, 8, 1, &bad_at), 8);
    memset(c, 0xFF, sizeof c);
    CHECK_EQ(bench_check(c, 0, 8, 1, &bad_at), 8);
    // Sectors past 2^32 differ too.
    bench_fill(a, 1ull << 32, 1, 5);
    bench_fill(c, 0, 1, 5);
    CHECK(memcmp(a, c, 512) != 0);
}

// --- the result line ---------------------------------------------------------------------------

static char joined[4096];
static unsigned pieces;
static bool saw_first, saw_last;
static bool pieces_fit;

static void collect(void *arg, const char *piece, bool first, bool last) {
    (void)arg;
    if (first) {
        joined[0] = '\0';
        pieces = 0;
        saw_first = true;
    }
    if (last)
        saw_last = true;
    pieces++;
    if (strlen(piece) > BENCH_PIECE_MAX || (!last && piece[strlen(piece) - 1] != ' '))
        pieces_fit = false;
    strncat(joined, piece, sizeof joined - strlen(joined) - 1);
}

static void synthetic(bench_t *b) {
    memset(b, 0, sizeof *b);
    for (unsigned i = 0; i < 16; i++)
        b->cid[i] = (uint8_t)(i == 0 ? 0 : i);
    // SC32G: maker 3, OEM "SD", name "SC32G", rev 8.0, serial 0x1a2b3c4d, 2023-05
    static const uint8_t cid[16] = {0x03, 'S', 'D', 'S', 'C', '3', '2', 'G', 0x80, 0x1a, 0x2b,
                                    0x3c, 0x4d, 0x01, 0x75, 0x01};
    memcpy(b->cid, cid, 16);
    b->card_sectors = 62333952;
    b->khz = 25000;
    b->fw = "0123456789ab";
    b->region_first = 100000;
    b->region_len = 131072;
    b->card_offset = 0;
    b->result = BENCH_RUN_OK;
    b->erased_first = true;
    b->erase_us = 1234567;
    b->cleaned = BENCH_CLEAN_OK;
    for (unsigned i = 0; i < BENCH_PATTERNS; i++) {
        bench_res_t *r = &b->res[i];
        r->state = BENCH_DONE;
        r->cmds = 1000 + i;
        r->us = 2000000 + 100000 * i;
        r->p50 = 100 + i;
        r->p99 = 1000 + i;
        r->p999 = 10000 + i;
        r->max = 100000 + i;
    }
    b->res[10].state = BENCH_SKIPPED;
    b->res[16].state = BENCH_PENDING;
    b->res[3].state = BENCH_STOPPED;
    b->res[3].failed = 2;
    b->res[3].bad_sectors = 1;
    b->bad_total = 1;
}

TEST(the_result_line_is_one_line_in_a_stable_order_and_form) {
    bench_t b;
    synthetic(&b);
    pieces_fit = true;
    saw_first = saw_last = false;
    bench_summary(&b, collect, NULL);
    CHECK(saw_first && saw_last && pieces_fit);
    CHECK(pieces > 5);
    CHECK(strchr(joined, '\n') == NULL);
    CHECK(joined[strlen(joined) - 1] != ' ');
    // The whole line, for a results file: any change to it is a change of the format. 16 bytes of
    // CID, 3 patterns' worth of states shown (stopped, with failures and a wrong sector), one
    // skipped and one not reached.
    static const char want[] =
        "sd bench: v=1 cid_mid=0x03 cid_oem=SD cid_name=SC32G cid_rev=8.0 cid_psn=0x1a2b3c4d "
        "cid_date=2023-05 size_mb=30436 bus=spi khz=25000 fw=0123456789ab enc=plain mode=free "
        "region_mb=64 region_at=100000 erase=1 erase_ms=1234 cleanup=ok bad=1 run=ok "
        "seq_w_512_mbps=0.24 seq_w_512_iops=500 seq_w_512_p50=100 seq_w_512_p99=1000 "
        "seq_w_512_p999=10000 seq_w_512_max=100000 seq_r_512_mbps=0.23 seq_r_512_iops=476 "
        "seq_r_512_p50=101 seq_r_512_p99=1001 seq_r_512_p999=10001 seq_r_512_max=100001 "
        "seq_w_4k_mbps=1.77 seq_w_4k_iops=455 seq_w_4k_p50=102 seq_w_4k_p99=1002 "
        "seq_w_4k_p999=10002 seq_w_4k_max=100002 seq_r_4k_mbps=1.70 seq_r_4k_iops=436 "
        "seq_r_4k_p50=103 seq_r_4k_p99=1003 seq_r_4k_p999=10003 seq_r_4k_max=100003 "
        "seq_r_4k_state=stopped seq_r_4k_failed=2 seq_r_4k_bad=1 seq_w_4k_a23_mbps=1.63 "
        "seq_w_4k_a23_iops=418 seq_w_4k_a23_p50=104 seq_w_4k_a23_p99=1004 seq_w_4k_a23_p999=10004 "
        "seq_w_4k_a23_max=100004 seq_w_32k_mbps=12.09 seq_w_32k_iops=386 seq_w_32k_p50=106 "
        "seq_w_32k_p99=1006 seq_w_32k_p999=10006 seq_w_32k_max=100006 seq_r_32k_mbps=11.65 "
        "seq_r_32k_iops=372 seq_r_32k_p50=107 seq_r_32k_p99=1007 seq_r_32k_p999=10007 "
        "seq_r_32k_max=100007 seq_w_32k_a23_mbps=11.25 seq_w_32k_a23_iops=360 "
        "seq_w_32k_a23_p50=108 seq_w_32k_a23_p99=1008 seq_w_32k_a23_p999=10008 "
        "seq_w_32k_a23_max=100008 seq_w_1m=skipped seq_r_1m_mbps=326.12 seq_r_1m_iops=326 "
        "seq_r_1m_p50=111 seq_r_1m_p99=1011 seq_r_1m_p999=10011 seq_r_1m_max=100011 "
        "seq_w_1m_a23_mbps=316.25 seq_w_1m_a23_iops=316 seq_w_1m_a23_p50=112 "
        "seq_w_1m_a23_p99=1012 seq_w_1m_a23_p999=10012 seq_w_1m_a23_max=100012 rnd_w_4k_mbps=1.16 "
        "rnd_w_4k_iops=298 rnd_w_4k_p50=114 rnd_w_4k_p99=1014 rnd_w_4k_p999=10014 "
        "rnd_w_4k_max=100014 rnd_r_4k_mbps=1.13 rnd_r_4k_iops=290 rnd_r_4k_p50=115 "
        "rnd_r_4k_p99=1015 rnd_r_4k_p999=10015 rnd_r_4k_max=100015 rnd_w_4k_a23=notrun";
    CHECK_EQ(strcmp(joined, want), 0);
    if (strcmp(joined, want) != 0)
        fprintf(stderr, "%s: the line is\n%s\n", test_current, joined);
}

// --- whole -------------------------------------------------------------------------------------

static bool whole_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    if (lba + n > card_sectors)
        return false;
    memcpy(buf, card + lba * 512, (size_t)n * 512);
    return true;
}

static bool whole_read_fails(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    (void)lba;
    (void)n;
    (void)buf;
    return false;
}

static void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static void blank_card(void) {
    fresh(0);
    memset(card, 0, (size_t)card_sectors * 512);
}

static void mbr_entry(unsigned e, uint8_t type, uint32_t start, uint32_t len) {
    uint8_t *ent = card + 446 + 16 * e;
    ent[4] = type;
    put32(ent + 8, start);
    put32(ent + 12, len);
    card[510] = 0x55;
    card[511] = 0xAA;
}

// An ext4 superblock's magic and the counts that make it look right, in the sector 2 on from `at`.
static void put_superblock(uint64_t at, bool sane) {
    uint8_t *sb = card + (at + 2) * 512;
    put16(sb + 56, 0xEF53);
    if (sane) {
        put32(sb, 1000);                        // inodes
        put32(sb + 4, 4000);                    // blocks
        put32(sb + 24, 2);                      // 4 KB blocks
        put16(sb + 58, 1);                      // clean
    }
}

static bool look(bench_whole_t *w) {
    return bench_whole_look(whole_read, NULL, card_sectors, 0, work_buf, w);
}

static bool said(const bench_whole_t *w, const char *text) {
    for (unsigned i = 0; i < w->nfound; i++)
        if (strstr(w->found[i], text))
            return true;
    return false;
}

static void put_guid_entry(unsigned e, const uint8_t *guid, uint64_t first, uint64_t last) {
    uint8_t *ent = card + 2 * 512 + (size_t)e * 128;
    memcpy(ent, guid, 16);
    ent[16] = 0x77;
    put64(ent + 32, first);
    put64(ent + 40, last);
}

static const uint8_t guid_basic[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87,
                                       0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
static const uint8_t guid_linux[16] = {0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E,
                                       0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4};
static const uint8_t guid_efi[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA,
                                     0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};

static void put_gpt(void) {
    mbr_entry(0, 0xEE, 1, 0xFFFFFFFF);
    uint8_t *h = card + 512;
    memcpy(h, "EFI PART", 8);
    put64(h + 72, 2);
    put32(h + 80, 128);
    put32(h + 84, 128);
}

TEST(whole_refuses_an_ext4_volume_and_an_encrypted_card_and_says_the_rest) {
    bench_whole_t w;
    // The formatted card: a partition table, the volume in its partition. Refused.
    fresh(0);
    CHECK(look(&w));
    CHECK(w.refuse);
    CHECK(strstr(w.why, "ext4") != NULL);
    // An encrypted card (the hold's volume starts past the header): refused by that alone.
    CHECK(bench_whole_look(whole_read, NULL, card_sectors, 8192, work_buf, &w));
    CHECK(w.refuse);
    CHECK(strstr(w.why, "encrypted") != NULL);
    // A volume on the whole card, with no partition table.
    blank_card();
    memcpy(card, golden, 16384);
    CHECK(card[510] != 0x55 || card[511] != 0xAA);
    CHECK(look(&w));
    CHECK(w.refuse);
    CHECK(strstr(w.why, "ext4") != NULL && strstr(w.why, "damaged") == NULL);
    // ...with a superblock that looks damaged (no blocks): refused, and said so.
    put32(card + 2 * 512 + 4, 0);
    CHECK(look(&w));
    CHECK(w.refuse);
    CHECK(strstr(w.why, "damaged") != NULL);
    // A superblock marked with errors, and one with a block size no ext4 has.
    put_superblock(0, true);
    card[2 * 512 + 58] = 2;
    CHECK(look(&w) && w.refuse && strstr(w.why, "damaged") != NULL);
    put_superblock(0, true);
    put32(card + 2 * 512 + 24, 9);
    CHECK(look(&w) && w.refuse && strstr(w.why, "damaged") != NULL);
    // An ext4 volume in a partition of the table, intact and damaged.
    blank_card();
    mbr_entry(0, 0x83, 8192, 100000);
    put_superblock(8192, true);
    CHECK(look(&w) && w.refuse);
    CHECK(strstr(w.why, "8192") != NULL && strstr(w.why, "damaged") == NULL);
    memset(card + (8192 + 2) * 512, 0, 512);
    put_superblock(8192, false);
    CHECK(look(&w) && w.refuse && strstr(w.why, "damaged") != NULL);
    // ...and in the GPT's.
    blank_card();
    put_gpt();
    put_guid_entry(0, guid_efi, 2048, 4095);
    put_guid_entry(1, guid_linux, 16384, 100000);
    put_superblock(16384, true);
    CHECK(look(&w) && w.refuse && strstr(w.why, "16384") != NULL);
    // The encryption header, at sector 0 and its backup at 4096: refused, whatever else is there.
    blank_card();
    memcpy(card, "SOS-CRYPT-CARD\0", 16);
    CHECK(look(&w) && w.refuse);
    CHECK(strstr(w.why, "encryption header") != NULL && strstr(w.why, "sector 0") != NULL);
    blank_card();
    memcpy(card + 4096 * 512, "SOS-CRYPT-CARD\0", 16);
    CHECK(look(&w) && w.refuse);
    CHECK(strstr(w.why, "encryption header") != NULL && strstr(w.why, "4096") != NULL);
    // A card that can't be read is not overwritten.
    CHECK(!bench_whole_look(whole_read_fails, NULL, card_sectors, 0, work_buf, &w));
    CHECK(w.why[0] != '\0');
}

// A table of an extended partition's chain at `at`: its logical partition from `at`, and the next
// table from the extended partition's start (0: the last).
static void ebr(uint64_t at, uint32_t start, uint32_t len, uint32_t next) {
    uint8_t *s = card + at * 512;
    s[446 + 4] = 0x83;
    put32(s + 446 + 8, start);
    put32(s + 446 + 12, len);
    if (next) {
        s[462 + 4] = 0x05;
        put32(s + 462 + 8, next);
        put32(s + 462 + 12, 64);
    }
    s[510] = 0x55;
    s[511] = 0xAA;
}

TEST(whole_looks_into_the_logical_partitions) {
    bench_whole_t w;
    for (unsigned t = 0; t < 2; t++) {
        blank_card();
        mbr_entry(0, t ? 0x0F : 0x05, 100, 4000);
        ebr(100, 64, 64, 300);
        ebr(100 + 300, 64, 64, 0);
        // No ext4: both are listed, after the extended one.
        CHECK(look(&w));
        CHECK(!w.refuse);
        CHECK(said(&w, "partition 2: type 0x83 (Linux), 0 MB, from sector 164"));
        CHECK(said(&w, "partition 3: type 0x83 (Linux), 0 MB, from sector 464"));
        // A volume in the second: refused.
        put_superblock(464, true);
        CHECK(look(&w));
        CHECK(w.refuse);
        CHECK(strstr(w.why, "ext4") != NULL && strstr(w.why, "464") != NULL);
    }
    // A GPT's entry past the sixteen that are listed.
    blank_card();
    mbr_entry(0, 0xEE, 1, 0xFFFFFFFF);
    uint8_t *h = card + 512;
    memcpy(h, "EFI PART", 8);
    put64(h + 72, 2);
    put32(h + 80, 128);
    put32(h + 84, 128);
    for (unsigned e = 0; e < 20; e++) {
        uint8_t *ent = card + 2 * 512 + 128 * e;
        ent[0] = 1;
        put64(ent + 32, 100 + 20 * e);
        put64(ent + 40, 100 + 20 * e + 10);
    }
    CHECK(look(&w) && !w.refuse);
    put_superblock(100 + 20 * 19, true);
    CHECK(look(&w) && w.refuse && strstr(w.why, "ext4") != NULL);
    // A chain that loops ends.
    blank_card();
    mbr_entry(0, 0x05, 100, 4000);
    ebr(100, 64, 64, 300);
    ebr(400, 64, 64, 300);
    CHECK(look(&w));
    CHECK(!w.refuse);
}

TEST(whole_goes_ahead_on_a_card_with_fat_or_exfat_and_says_what_it_found) {
    bench_whole_t w;
    // Nothing recognisable: said.
    blank_card();
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK_EQ(w.nfound, 1);
    CHECK(said(&w, "nothing recognisable"));
    // A FAT32 card as sold: an MBR with one partition, from sector 8192.
    blank_card();
    mbr_entry(0, 0x0C, 8192, 4194304);
    memset(card + 8192 * 512, 0x5A, 512);
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "MBR partition table"));
    CHECK(said(&w, "partition 1: type 0x0C (FAT32), 2048 MB, from sector 8192"));
    // An exFAT card: type 7, a large one in GB.
    blank_card();
    mbr_entry(0, 0x07, 32768, 61415424);
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "type 0x07 (exFAT or NTFS), 29 GB, from sector 32768"));
    // Two partitions, a Linux one with no superblock (not ext4, or a ruined one), and an empty
    // table.
    blank_card();
    mbr_entry(0, 0x0B, 2048, 20480);
    mbr_entry(1, 0x83, 30000, 40960);
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "partition 1: type 0x0B (FAT32), 10 MB, from sector 2048"));
    CHECK(said(&w, "partition 2: type 0x83 (Linux), 20 MB, from sector 30000"));
    blank_card();
    card[510] = 0x55;
    card[511] = 0xAA;
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "an MBR with no partitions in it"));
    // A FAT volume on the whole card, no table; an exFAT one.
    blank_card();
    card[0] = 0xEB;
    card[1] = 0x58;
    card[2] = 0x90;
    memcpy(card + 82, "FAT32   ", 8);
    card[510] = 0x55;
    card[511] = 0xAA;
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "a FAT32 volume starts at sector 0"));
    blank_card();
    memcpy(card + 3, "EXFAT   ", 8);
    card[510] = 0x55;
    card[511] = 0xAA;
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "an exFAT volume starts at sector 0"));
    // A GPT: its partitions with their types and sizes.
    blank_card();
    put_gpt();
    put_guid_entry(0, guid_efi, 2048, 4095);
    put_guid_entry(1, guid_basic, 8192, 8192 + 204800 - 1);
    put_guid_entry(2, guid_linux, card_sectors + 100, card_sectors + 1000);   // past the card's end
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(said(&w, "protective MBR"));
    CHECK(said(&w, "GPT partition table"));
    CHECK(said(&w, "partition 1: EFI system, 1 MB, from sector 2048"));
    CHECK(said(&w, "partition 2: FAT, exFAT or NTFS, 100 MB, from sector 8192"));
    CHECK(said(&w, "partition 3: Linux"));
    // More partitions than lines: the rest are counted.
    blank_card();
    put_gpt();
    for (unsigned e = 0; e < 12; e++)
        put_guid_entry(e, guid_basic, 8192 + e * 2048, 8192 + e * 2048 + 2047);
    CHECK(look(&w));
    CHECK(!w.refuse);
    CHECK(w.nfound <= BENCH_FOUND_LINES);
    CHECK(said(&w, "and 7 more partitions"));
}

TEST(the_offset_must_fit_the_card_and_the_erase_info) {
    char why[160];
    CHECK(bench_offset_ok(false, 0, true, 0, why, sizeof why));
    CHECK(bench_offset_ok(true, 8192, true, 8192, why, sizeof why));
    // The erase info could not be had (its offset reads 0): the card's own is the one used.
    CHECK(bench_offset_ok(true, 8192, false, 0, why, sizeof why));
    CHECK(bench_offset_ok(false, 0, false, 0, why, sizeof why));
    // An encrypted card with no offset, a plain one with one, the two sources disagreeing.
    CHECK(!bench_offset_ok(true, 0, false, 0, why, sizeof why));
    CHECK(strstr(why, "encrypted") != NULL);
    CHECK(!bench_offset_ok(false, 8192, false, 0, why, sizeof why));
    CHECK(strstr(why, "plain") != NULL);
    CHECK(!bench_offset_ok(true, 8192, true, 0, why, sizeof why));
    CHECK(strstr(why, "erase info") != NULL);
}

// --- the runs ----------------------------------------------------------------------------------

static void full_run_checks(bench_t *b, bool erase_first) {
    CHECK_EQ(b->result, BENCH_RUN_OK);
    CHECK_EQ(b->bad_total, 0);
    CHECK_EQ(b->cleaned, BENCH_CLEAN_OK);
    unsigned reported = 0;
    for (unsigned i = 0; i < BENCH_PATTERNS; i++) {
        CHECK_EQ(b->res[i].state, BENCH_DONE);
        CHECK_EQ(b->res[i].cmds, b->res[i].ncmds);
        CHECK_EQ(b->res[i].failed, 0);
        reported += bench_patterns[i].report;
    }
    CHECK_EQ(rows, reported);                   // a table row for each pattern that is shown
    CHECK_EQ(last_progress, bench_total(b));
    CHECK_EQ(b->erased_first, erase_first);
    // Every write call and read call of every pattern, once.
    unsigned w = 0, r = 0;
    for (unsigned i = 0; i < BENCH_PATTERNS; i++) {
        if (bench_patterns[i].write)
            w += calls_of(b, i);
        else
            r += calls_of(b, i);
    }
    CHECK_EQ(fake.write_calls, w);
    CHECK_EQ(fake.read_calls, r);
}

TEST(only_free_sectors_in_the_region_are_written_or_erased_and_the_volume_goes_on_working) {
    for (unsigned h = 0; h < 2; h++) {
        bench_t b;
        trim_t t;
        bench_free(&b, &t, h ? 8192 : 0, h ? 2048 : 8192, 8192, REGION_SECTORS, false);
        CHECK_EQ(b.region_len, REGION_SECTORS);
        CHECK(b.erase_len >= b.region_len && b.erase_len <= t.best_n);
        // The region is on free blocks, aligned inward to the unit in the card's sectors.
        CHECK_EQ(((uint64_t)b.region_first + offset) % b.align, 0);
        CHECK_EQ(b.erase_len % b.align, 0);
        CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
        full_run_checks(&b, false);
        check_image(&b, before, true);
        // Something was written and read through the whole region's start, and erased at the end.
        CHECK(b.written_hi > 0 && b.written_hi <= b.region_len);
        CHECK(fake.erase_calls > 0);
        // Nothing the volume uses was touched: it mounts, reads its files, takes writes, checks.
        mount_checks_and_writes();
    }
}

TEST(erase_clears_the_region_before_the_run_and_says_how_long) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, true);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    full_run_checks(&b, true);
    check_image(&b, before, true);
    // The erase came before the first write, and its time is the erases' (the fake's clock).
    CHECK(fake.erase_first_write >= 1);
    CHECK_EQ(b.erase_us, (uint64_t)fake.erase_first_write * fake.erase_us);
    CHECK(!b.erase_failed);
    // Without it the card is measured as it is: no erase before the first write.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(fake.erase_first_write, 0);
    CHECK_EQ(b.erase_us, 0);
    CHECK(!b.erased_first);
}

TEST(what_was_written_is_erased_at_the_end_whatever_the_card_is) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 8192, 2048, 8192, REGION_SECTORS, false);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    // Every sector written reads as the erase's fill, and nothing was erased that wasn't free.
    unsigned wrote = 0, left = 0;
    for (uint64_t c = 0; c < card_sectors; c++) {
        wrote += wrote_flag[c];
        if (wrote_flag[c] && card[c * 512] != 0xFF)
            left++;
    }
    CHECK(wrote > 0);
    CHECK_EQ(left, 0);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    CHECK(b.cleanup_us > 0);
    check_image(&b, before, true);
}

TEST(the_region_is_capped_to_what_is_free) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, 1ull << 40, false);
    CHECK_EQ(b.region_len, t.best_n);
    CHECK(b.region_len <= t.free_sectors);
    CHECK_EQ(b.erase_len, b.region_len);
    // A unit larger than every run: no aligned region; the longest run as it is, never erased.
    bench_free(&b, &t, 0, 1u << 20, 1u << 20, REGION_SECTORS, true);
    CHECK_EQ(t.best_n, 0);
    CHECK(t.big_n > 0);
    CHECK_EQ(b.region_len, REGION_SECTORS);
    CHECK_EQ(b.region_first, t.big_first);
    CHECK_EQ(b.erase_len, 0);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(fake.erase_calls, 0);              // nothing sent, `erase` or the cleanup
    CHECK_EQ(b.cleaned, BENCH_CLEAN_SKIPPED);
    CHECK_EQ(fake.outside, 0);
    CHECK_EQ(fake.in_use, 0);
    // No room at all.
    CHECK(!bench_region(&b, 100, 0, 0, 0, 7));
    CHECK(!bench_region(&b, 0, 0, 100000, 0, 100000));
}

TEST(the_verify_catches_a_corrupted_read) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.corrupt_read_at = 7;                   // a read of the first read pattern (512 B)
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(b.bad_total, 1);
    CHECK_EQ(b.res[1].bad_sectors, 1);          // seq_r_512
    CHECK_EQ(b.res[1].first_bad, (uint64_t)b.region_first + offset + 6);
    // It shows in the table's row and in the result line.
    char row[200];
    bench_row(&b, 1, row, sizeof row);
    CHECK(strstr(row, "1 sectors read back wrong") != NULL);
    pieces_fit = true;
    bench_summary(&b, collect, NULL);
    CHECK(strstr(joined, " bad=1 ") != NULL);
    CHECK(strstr(joined, "seq_r_512_bad=1") != NULL);
    // A write the card dropped is found the same way: the next read has other data.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.corrupt_read_at = 8192 + 100;          // in a later pattern (the 4 KB reads)
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(b.bad_total, 1);
    // Cleaned up all the same.
    check_image(&b, before, true);
}

TEST(a_stop_mid_run_says_where_and_still_erases_what_was_written) {
    bench_t b;
    trim_t t;
    // In the first pattern's writes.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.stop_after = 100;
    CHECK_EQ(bench_run(&b), BENCH_RUN_STOPPED);
    CHECK_EQ(b.pattern_at, 0);
    CHECK_EQ(b.cmd_at, 100);
    CHECK_EQ(b.res[0].state, BENCH_STOPPED);
    CHECK_EQ(b.res[0].cmds, 100);
    CHECK_EQ(b.res[1].state, BENCH_PENDING);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    CHECK_EQ(b.written_hi, 100);
    CHECK(fake.erase_calls >= 1);
    check_image(&b, before, true);
    // In the middle of the fourth pattern (4 KB reads), after earlier ones wrote 512 B and 4 KB.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.stop_after = 8192 + 8192 + 1024 + 50;
    CHECK_EQ(bench_run(&b), BENCH_RUN_STOPPED);
    CHECK_EQ(b.pattern_at, 3);
    CHECK_EQ(b.res[2].state, BENCH_DONE);
    CHECK_EQ(b.res[3].state, BENCH_STOPPED);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    check_image(&b, before, true);
    // Between the calls of a 1 MB command: that command isn't counted, what it wrote is erased.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    bench_total(&b);
    unsigned before_1m = 0;
    for (unsigned i = 0; i < 10; i++)
        before_1m += calls_of(&b, i);
    fake.stop_after = before_1m + 5;
    CHECK_EQ(bench_run(&b), BENCH_RUN_STOPPED);
    CHECK_EQ(b.pattern_at, 10);
    CHECK_EQ(b.cmd_at, 0);
    CHECK_EQ(b.res[10].cmds, 0);
    CHECK_EQ(b.res[10].state, BENCH_STOPPED);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    check_image(&b, before, true);
}

TEST(a_stop_before_the_first_command_writes_and_erases_nothing) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.stop_after = 1;
    // The first read or write call has already counted by the time it is asked: ask at once.
    fake.write_calls = 1;
    CHECK_EQ(bench_run(&b), BENCH_RUN_STOPPED);
    CHECK_EQ(b.res[0].cmds, 0);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_NONE);
    CHECK_EQ(fake.erase_calls, 0);
    CHECK_EQ(fake.outside, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
}

TEST(acmd23_is_asked_for_only_in_the_writes_that_say_so_and_with_their_count) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    // Four patterns ask: 4 KB, 32 KB and 1 MB sequential (the whole stream's blocks), and each 4 KB
    // random write (its own 8 blocks). Never the 512 B writes, the plain ones or any read.
    CHECK_EQ(fake.nhints, 4);
    CHECK_EQ(fake.hints[0], 1024 * 8);
    CHECK_EQ(fake.hints[1], 128 * 64);
    CHECK_EQ(fake.hints[2], 4 * 2048);
    CHECK_EQ(fake.hints[3], 8);
    // Write calls under a hint: those of the four patterns, no others.
    unsigned want = calls_of(&b, 4) + calls_of(&b, 8) + calls_of(&b, 12) + calls_of(&b, 16);
    CHECK_EQ(fake.hinted_writes, want);
    // Off when the run ends, whatever ended it.
    CHECK_EQ(fake.hint, 0);
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.stop_after = 8192 + 8192 + 1024 + 1024 + 100;      // inside the first ACMD23 pattern
    CHECK_EQ(bench_run(&b), BENCH_RUN_STOPPED);
    CHECK_EQ(fake.hint, 0);
    // A card with no ACMD23 hook (NULL) runs the same patterns.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    b.pre_erase = NULL;
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(fake.hint_calls, 0);
    CHECK_EQ(b.bad_total, 0);
}

TEST(a_card_that_stops_answering_ends_the_run_and_what_was_written_is_still_erased) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.fail_writes_from = 200;
    CHECK_EQ(bench_run(&b), BENCH_RUN_FAILED);
    CHECK_EQ(b.res[0].state, BENCH_FAILED);
    CHECK_EQ(b.res[0].failed, BENCH_GIVE_UP);
    CHECK_EQ(b.res[0].cmds, 199);
    CHECK_EQ(b.res[1].state, BENCH_PENDING);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    check_image(&b, before, true);
    // An erase that never ends (ABORT) in the cleanup: nothing more is sent to the card.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, false);
    fake.abort_erase_at = 1;
    CHECK_EQ(bench_run(&b), BENCH_RUN_FAILED);
    CHECK(b.aborted);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_FAILED);
    CHECK_EQ(fake.erases_after_abort, 0);
    CHECK_EQ(fake.erase_calls, 1);
    // ...and in the erase before the run: nothing is written at all.
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, true);
    fake.abort_erase_at = 1;
    CHECK_EQ(bench_run(&b), BENCH_RUN_FAILED);
    CHECK_EQ(fake.write_calls, 0);
    CHECK_EQ(fake.read_calls, 0);
    CHECK_EQ(fake.erases_after_abort, 0);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_NONE);
}

TEST(erases_that_fail_are_said_and_do_not_end_the_run) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, true);
    fake.fail_erases = 1;
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK(b.erase_failed);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_FAILED);
    CHECK_EQ(b.bad_total, 0);
}

TEST(whole_runs_on_the_card_past_sector_8192_and_touches_nothing_before_it) {
    bench_t b;
    trim_t t;
    // A blank card: the volume's size, no table.
    fresh(0);
    memset(card, 0x77, (size_t)card_sectors * 512);
    snapshot();
    setup_bench(&b, 2048, 8192);
    whole_mode = true;
    b.whole = true;
    memset(&t, 0, sizeof t);
    t.align = b.align;
    t.card_offset = 0;
    uint64_t a_first, a_n;
    trim_inward(&t, BENCH_FIRST_SECTOR, card_sectors - BENCH_FIRST_SECTOR, &a_first, &a_n);
    CHECK_EQ(a_first, BENCH_FIRST_SECTOR);
    CHECK(bench_region(&b, REGION_SECTORS, a_first, a_n, BENCH_FIRST_SECTOR,
                       card_sectors - BENCH_FIRST_SECTOR));
    CHECK_EQ(b.region_first, BENCH_FIRST_SECTOR);
    set_room(&b);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    CHECK_EQ(fake.outside, 0);
    CHECK_EQ(memcmp(before, card, (size_t)BENCH_FIRST_SECTOR * 512), 0);
    CHECK_EQ(b.cleaned, BENCH_CLEAN_OK);
    // Sectors written and erased by the run, and nothing else changed.
    unsigned changed = 0;
    for (uint64_t c = 0; c < card_sectors; c++)
        if (!wrote_flag[c] && !erased_flag[c])
            changed += memcmp(card + c * 512, before + c * 512, 512) != 0;
    CHECK_EQ(changed, 0);
    whole_mode = false;
}

// --- the bound ---------------------------------------------------------------------------------

// The glue's wrappers (sd_bench.c write_raw and erase_vol), in front of the fake card: the same
// bench_bound_* calls. sd_bench.c itself needs the SDK and is not built here.
static bench_bound_t g_bound;

static bool g_write(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf) {
    if (!bench_bound_write(&g_bound, lba, n))
        return false;
    return f_write(ctx, lba, n, buf);
}

static trim_erase_t g_erase(void *ctx, uint64_t lba, uint32_t n) {
    if (!bench_bound_erase(&g_bound, lba, n))
        return TRIM_ERASE_ABORT;
    return f_erase(ctx, lba, n);
}

TEST(the_bound_allows_the_region_and_nothing_outside_it) {
    bench_bound_t bd;
    bench_t b;
    memset(&b, 0, sizeof b);
    bench_bound_clear(&bd);
    // Empty until set: nothing is allowed.
    CHECK(!bench_bound_write(&bd, 0, 1));
    CHECK(bd.violated);
    CHECK(!bench_bound_erase(&bd, 0, 1));
    b.region_first = 1000;
    b.region_len = 400;
    b.erase_len = 512;
    b.card_offset = 8192;
    bench_bound_clear(&bd);
    bench_bound_set(&bd, &b);
    CHECK(bench_bound_write(&bd, 9192, 400));           // all of it
    CHECK(bench_bound_write(&bd, 9192, 1));
    CHECK(bench_bound_write(&bd, 9591, 1));             // the last sector
    CHECK(bench_bound_erase(&bd, 1000, 512));           // the whole erase
    CHECK(bench_bound_erase(&bd, 1511, 1));
    CHECK(!bd.violated);
    // Every way out is refused, and the bound stays violated.
    CHECK(!bench_bound_write(&bd, 9191, 1));            // one before (the volume's own sector)
    CHECK(bd.violated);
    bd.violated = false;
    CHECK(!bench_bound_write(&bd, 9592, 1));            // one past
    CHECK(!bench_bound_write(&bd, 9591, 2));            // starts in, ends out
    CHECK(!bench_bound_write(&bd, 9190, 3));            // starts out, ends in
    CHECK(!bench_bound_write(&bd, 1000, 1));            // the region's number, not by the offset
    CHECK(!bench_bound_write(&bd, 9192, 0));            // nothing to write
    CHECK(!bench_bound_write(&bd, UINT64_MAX - 1, 5));  // wraps
    CHECK(!bench_bound_erase(&bd, 999, 1));
    CHECK(!bench_bound_erase(&bd, 1512, 1));
    CHECK(!bench_bound_erase(&bd, 1000, 513));
    CHECK(!bench_bound_erase(&bd, 9192, 1));            // a card sector given as a volume's
    CHECK(bd.violated);
    // No erase covers nothing: no erase is allowed.
    b.erase_len = 0;
    bench_bound_clear(&bd);
    bench_bound_set(&bd, &b);
    CHECK(!bench_bound_erase(&bd, 1000, 1));
}

TEST(a_run_through_the_bound_stays_in_its_region_on_a_plain_and_an_encrypted_card) {
    for (unsigned h = 0; h < 2; h++) {
        bench_t b;
        trim_t t;
        bench_free(&b, &t, h ? 8192 : 0, 2048, 8192, REGION_SECTORS, true);
        b.write = g_write;
        b.erase = g_erase;
        bench_bound_clear(&g_bound);
        bench_bound_set(&g_bound, &b);
        CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
        CHECK(!g_bound.violated);
        full_run_checks(&b, true);
        check_image(&b, before, true);
        CHECK_EQ(b.card_offset, h ? 8192u : 0u);
        CHECK(g_bound.write_lo == b.region_first + b.card_offset);
    }
}

TEST(a_region_that_is_wrong_is_stopped_before_the_card_and_fails_the_run) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 8192, 2048, 8192, REGION_SECTORS, true);
    b.write = g_write;
    b.erase = g_erase;
    bench_bound_clear(&g_bound);
    bench_bound_set(&g_bound, &b);
    // The region arithmetic gone wrong (here: a region twice as long as the one the bound has,
    // and an erase longer): what lies past the bound is never sent.
    b.region_len *= 2;
    b.erase_len *= 2;
    bench_run_t r = bench_run(&b);
    CHECK(r != BENCH_RUN_OK);
    CHECK(g_bound.violated);
    CHECK_EQ(fake.outside, 0);
    CHECK_EQ(fake.in_use, 0);
    // A card offset that is wrong (0 on an encrypted card, the header's sectors): the writes
    // would fall in the header; they are not sent.
    bench_free(&b, &t, 8192, 2048, 8192, REGION_SECTORS, false);
    b.write = g_write;
    b.erase = g_erase;
    bench_bound_clear(&g_bound);
    bench_bound_set(&g_bound, &b);
    b.card_offset = 0;
    CHECK(bench_run(&b) != BENCH_RUN_OK);
    CHECK(g_bound.violated);
    CHECK_EQ(fake.write_calls, 0);
    for (uint64_t c = 0; c < 8192; c++)
        CHECK(!wrote_flag[c] && !erased_flag[c]);
}

TEST(the_table_row_and_the_line_of_a_real_run_are_whole) {
    bench_t b;
    trim_t t;
    bench_free(&b, &t, 0, 2048, 8192, REGION_SECTORS, true);
    CHECK_EQ(bench_run(&b), BENCH_RUN_OK);
    // The fake's costs: a 512 B write is 100 + 10 us; the median is that, to the bucket.
    CHECK(b.res[0].p50 >= 110 && b.res[0].p50 <= 111);
    CHECK_EQ(b.res[0].max, 110);
    // 8192 commands in 8192 * 110 us: 0.45 MB/s, 9090 IOPS.
    char row[200];
    bench_row(&b, 0, row, sizeof row);
    CHECK(strstr(row, "seq write 512 B") == row);
    CHECK(strstr(row, " 8192x") != NULL);
    CHECK(strstr(row, "9090 IOPS") != NULL);
    CHECK(strstr(row, "p99.9") != NULL);
    CHECK(strlen(row) < 150);
    pieces_fit = true;
    bench_summary(&b, collect, NULL);
    CHECK(pieces_fit);
    CHECK(strncmp(joined, "sd bench: v=1 cid_mid=0x03 ", 27) == 0);
    CHECK(strstr(joined, " bus=spi khz=25000 fw=0123456789ab enc=plain mode=free ") != NULL);
    CHECK(strstr(joined, " erase=1 ") != NULL);
    CHECK(strstr(joined, " cleanup=ok bad=0 run=ok ") != NULL);
    b.slowed = true;                    // errors put the card back to 25 MHz: no whole run
    pieces_fit = true;
    bench_summary(&b, collect, NULL);
    CHECK(pieces_fit && strstr(joined, " cleanup=ok bad=0 run=slowed ") != NULL);
    b.slowed = false;
    bench_summary(&b, collect, NULL);
    CHECK(strstr(joined, "seq_w_512_iops=9090 ") != NULL);
    CHECK(strstr(joined, "rnd_w_4k_a23_max=") != NULL);
    // The read-backs that only verify are not in it.
    CHECK(strstr(joined, "seq_r_4k_a23") == NULL);
    // Fixed memory: the job's structures are small.
    CHECK(sizeof(bench_t) + sizeof(trim_t) + BENCH_BUF_BYTES < 36 * 1024);
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    srand(1);
    make_volume();
    RUN(the_percentiles_are_right_on_known_inputs);
    RUN(a_bucket_is_never_more_than_an_eighth_wide_and_holds_its_value);
    RUN(the_data_comes_from_the_seed_and_the_sector_and_a_wrong_sector_is_found);
    RUN(the_result_line_is_one_line_in_a_stable_order_and_form);
    RUN(whole_refuses_an_ext4_volume_and_an_encrypted_card_and_says_the_rest);
    RUN(whole_looks_into_the_logical_partitions);
    RUN(whole_goes_ahead_on_a_card_with_fat_or_exfat_and_says_what_it_found);
    RUN(the_offset_must_fit_the_card_and_the_erase_info);
    RUN(only_free_sectors_in_the_region_are_written_or_erased_and_the_volume_goes_on_working);
    RUN(erase_clears_the_region_before_the_run_and_says_how_long);
    RUN(what_was_written_is_erased_at_the_end_whatever_the_card_is);
    RUN(the_region_is_capped_to_what_is_free);
    RUN(the_verify_catches_a_corrupted_read);
    RUN(a_stop_mid_run_says_where_and_still_erases_what_was_written);
    RUN(a_stop_before_the_first_command_writes_and_erases_nothing);
    RUN(acmd23_is_asked_for_only_in_the_writes_that_say_so_and_with_their_count);
    RUN(a_card_that_stops_answering_ends_the_run_and_what_was_written_is_still_erased);
    RUN(erases_that_fail_are_said_and_do_not_end_the_run);
    RUN(whole_runs_on_the_card_past_sector_8192_and_touches_nothing_before_it);
    RUN(the_bound_allows_the_region_and_nothing_outside_it);
    RUN(a_run_through_the_bound_stays_in_its_region_on_a_plain_and_an_encrypted_card);
    RUN(a_region_that_is_wrong_is_stopped_before_the_card_and_fails_the_run);
    RUN(the_table_row_and_the_line_of_a_real_run_are_whole);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
