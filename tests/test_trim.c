// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd trim`'s free map and erase loop (src/files/trim.c) against a card in memory: a volume of
// SOS's shape (a partition table, then an ext4 volume made and filled through the file layer),
// with a fake erase that records its ranges and fills them with 0xFF, with random bytes or with
// zeros. Each case checks, against the volume's bitmaps read here by other code, that only free
// blocks inside the partition were erased (every other byte of the card is as it was), and that
// afterwards e2fsck passes, every file reads as it did, and the card mounts and takes writes.
// An encrypted card's layout (the volume past a header, erase ranges aligned to the card's
// unit), a block group with BLOCK_UNINIT, volumes the trim must refuse, a stop partway, a card
// that fails its erase, and a power cut at each of several erases are cases too.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4_blockdev.h>

#include "ext4_ramdisk.h"
#include "files/trim.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define SMALL_BYTES (144u << 20)        // two block groups: 128 MB and 16 MB
#define BIG_BYTES (1280ull << 20)       // ten groups: the superblock copies of 1, 3, 5, 7, 9
#define HEADER_SECTORS 8192u            // an encrypted card's header area (SDCRYPT_OFFSET)
#define BACKUP_SECTOR 4096u             // the header's backup
#define SPB 8u
#define MAX_BLOCKS ((uint32_t)(BIG_BYTES / 4096u))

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
        fprintf(stderr, "test_trim: out of memory\n");
        exit(1);
    }
    memset(card, 0, (size_t)card_sectors * 512);
    paint_header();
    uint64_t start, count;
    if (!ext4_part_table(volume_at(0), volume_sectors(), 0x12345678u, &start, &count)) {
        fprintf(stderr, "test_trim: no partition table\n");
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
        fprintf(stderr, "test_trim: no mount: %s (%d) %s\n", why.words ? why.words : "", why.code,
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
        fprintf(stderr, "test_trim: format: %s (%d)\n", why.words, why.code);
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

typedef struct {
    uint64_t lba;
    uint32_t n;
} range_t;

static struct {
    range_t ranges[16384];
    unsigned calls;
    unsigned nranges;                   // the erases that were done: ranges[0 .. nranges - 1]
    int fill;                           // 0xFF, 0x00, or -1: random bytes
    unsigned abort_at;                  // the erase with this number (1-based) answers ABORT
    unsigned stop_after;                // the stop is asked after this many erases (0: never)
    unsigned fail_from, fail_count;     // erases numbered from fail_from (1-based) fail
    unsigned cut_at;                    // before this erase, the card's bytes are copied (0: none)
    uint8_t *cut_copy;
    unsigned reads;
} fake;

static bool fake_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf) {
    (void)ctx;
    fake.reads++;
    if (lba > volume_sectors() || n > volume_sectors() - lba)
        return false;
    memcpy(buf, volume_at(lba), (size_t)n * 512);
    return true;
}

static trim_erase_t fake_erase(void *ctx, uint64_t lba, uint32_t n) {
    (void)ctx;
    fake.calls++;
    if (fake.cut_at && fake.calls == fake.cut_at)
        memcpy(fake.cut_copy, part(), part_bytes);
    if (fake.abort_at && fake.calls == fake.abort_at)
        return TRIM_ERASE_ABORT;
    if (fake.fail_from && fake.calls >= fake.fail_from &&
        fake.calls < fake.fail_from + fake.fail_count)
        return TRIM_ERASE_FAILED;
    if (fake.nranges < sizeof fake.ranges / sizeof fake.ranges[0])
        fake.ranges[fake.nranges++] = (range_t){ lba, n };
    if (lba + n > volume_sectors())
        return TRIM_ERASE_FAILED;
    uint8_t *p = volume_at(lba);
    if (fake.fill >= 0)
        memset(p, fake.fill, (size_t)n * 512);
    else
        for (size_t i = 0; i < (size_t)n * 512; i++)
            p[i] = (uint8_t)rand();
    return TRIM_ERASE_OK;
}

static bool fake_stop(void *ctx) {
    (void)ctx;
    return fake.stop_after && fake.calls >= fake.stop_after;
}

static unsigned lines_said;
static char last_line[160];

static void fake_line(void *ctx, const char *text) {
    (void)ctx;
    lines_said++;
    snprintf(last_line, sizeof last_line, "%s", text);
}

static uint8_t work_buf[TRIM_BUF_BYTES] __attribute__((aligned(4)));

static void setup_trim(trim_t *t, uint32_t align, uint32_t chunk) {
    memset(t, 0, sizeof *t);
    memset(&fake, 0, sizeof fake);
    fake.fill = 0xFF;
    lines_said = 0;
    t->read = fake_read;
    t->erase = fake_erase;
    t->stop = fake_stop;
    t->line = fake_line;
    t->buf = work_buf;
    t->volume_sectors = volume_sectors();
    t->card_offset = offset;
    t->align = align;
    t->chunk = chunk;
}

// What a finished or stopped trim did, against the card as it was before (`before`, the whole
// card) and the free map of the volume then (read_bitmaps(), already called):
//   every range lies inside the partition and on free blocks only, aligned in the card's
//   sectors, within a chunk; every sector outside the ranges is as it was; every sector
//   inside them is the fill (a random fill: not what it was).
static void check_erased(const trim_t *t, const uint8_t *before, uint32_t align, uint32_t chunk) {
    uint64_t total = 0;
    unsigned calls = fake.nranges;
    static uint8_t touched[1u << 19];       // a bit a sector of the card: 4M sectors, 2 GB
    memset(touched, 0, sizeof touched);
    for (unsigned i = 0; i < calls; i++) {
        range_t r = fake.ranges[i];
        total += r.n;
        CHECK(r.lba >= part_start && r.lba + r.n <= part_start + part_count);
        CHECK(r.n <= chunk);
        uint64_t cs = (uint64_t)offset + r.lba;
        if (align > 1) {
            CHECK_EQ(cs % align, 0);
            CHECK_EQ((cs + r.n) % align, 0);
        }
        CHECK(r.lba >= part_start);
        for (uint64_t s = r.lba; s < r.lba + r.n; s++) {
            uint64_t blk = (s - part_start) / SPB;
            if (blk >= part_bytes / 4096 || !free_map[blk]) {
                CHECK(false);
                return;
            }
            uint64_t c = (uint64_t)offset + s;
            touched[c >> 3] |= (uint8_t)(1u << (c & 7));
        }
    }
    CHECK_EQ(total, t->erased_sectors);
    unsigned bad_outside = 0, bad_inside = 0;
    for (uint64_t c = 0; c < card_sectors; c++) {
        bool in = (touched[c >> 3] >> (c & 7)) & 1;
        const uint8_t *now_p = card + c * 512, *was = before + c * 512;
        if (!in) {
            bad_outside += memcmp(now_p, was, 512) != 0;
        } else if (fake.fill >= 0) {
            for (unsigned i = 0; i < 512; i++)
                if (now_p[i] != (uint8_t)fake.fill) {
                    bad_inside++;
                    break;
                }
        }
    }
    CHECK_EQ(bad_outside, 0);
    CHECK_EQ(bad_inside, 0);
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

// --- the cases ---------------------------------------------------------------------------------

// One whole trim of a fresh card with `fill`, in a layout: the checks above, then the card
// mounts, reads every file, takes writes, and e2fsck passes.
static void whole_trim(uint32_t header, int fill, uint32_t align, uint32_t chunk) {
    fresh(header);
    snapshot();
    read_bitmaps(part());
    trim_t t;
    setup_trim(&t, align, chunk);
    fake.fill = fill;
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(t.part_start, part_start);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(fake.calls, 0);                    // the survey erases nothing
    CHECK_EQ(t.free_sectors, (uint64_t)free_blocks * SPB);
    CHECK(t.runs > 3);
    CHECK(t.erasable_sectors <= t.free_sectors);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    CHECK_EQ(t.erased_sectors, t.erasable_sectors);
    CHECK_EQ(t.failed_chunks, 0);
    CHECK(t.erased_sectors > 0);
    check_erased(&t, before, align, chunk ? chunk : 8192);
    if (offset) {                               // the header, its backup, the partition table
        CHECK_EQ(memcmp(before, card, (size_t)offset * 512), 0);
        CHECK_EQ(memcmp(before + (size_t)BACKUP_SECTOR * 512, card + (size_t)BACKUP_SECTOR * 512, 512),
                 0);
    }
    CHECK_EQ(memcmp(before + (size_t)offset * 512, card + (size_t)offset * 512,
                    (size_t)part_start * 512), 0);
    mount_checks_and_writes();
}

TEST(only_free_blocks_are_erased_and_the_card_goes_on_working) {
    whole_trim(0, 0xFF, 1, 64);          // many small chunks: every run in pieces
}

TEST(random_bytes_in_the_erased_blocks_do_no_harm) {
    whole_trim(0, -1, 1, 8192);
    srand(7);
}

TEST(zeros_in_the_erased_blocks_do_no_harm) {
    whole_trim(0, 0x00, 1, 8192);
}

TEST(an_encrypted_layout_keeps_the_header_and_aligns_to_the_unit) {
    whole_trim(HEADER_SECTORS, 0xFF, 2048, 8192);       // a 1 MB unit, 4 MB chunks
    whole_trim(HEADER_SECTORS, -1, 8192, 8192);          // a 4 MB unit
    whole_trim(HEADER_SECTORS, 0xFF, 32768, 32768);     // a 16 MB unit: chunks of one
}

TEST(a_unit_larger_than_every_run_erases_nothing) {
    fresh(0);
    snapshot();
    trim_t t;
    setup_trim(&t, 1u << 20, 1u << 20);         // 512 MB: no free run holds one
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(t.erasable_sectors, 0);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    CHECK_EQ(fake.calls, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
}

TEST(the_survey_lists_the_first_ranges_and_counts_the_rest) {
    fresh(HEADER_SECTORS);
    trim_t t;
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    unsigned listed = t.runs < TRIM_LINES_MAX ? t.runs : TRIM_LINES_MAX;
    CHECK_EQ(lines_said, listed + (t.runs > TRIM_LINES_MAX ? 1 : 0));
    CHECK(t.runs >= 4);
}

// The file just removed when the card was let go: its blocks are free in the committed volume,
// so a trim erases them.
TEST(a_file_removed_just_before_the_unmount_is_trimmed) {
    fresh(0);
    mount_or_die();
    CHECK_EQ(put("/late", 3u << 20, 99), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/late"), FS_OK);     // freed in the group left open
    fs_unmount();                                      // commits it, and stops the journal
    CHECK_EQ(fsck(), 0);
    snapshot();
    read_bitmaps(part());
    trim_t t;
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    check_erased(&t, before, 1, 8192);
    CHECK(t.erased_sectors >= (3u << 20) / 512);
    mount_checks_and_writes();
}

// A volume the file system hadn't let go of (the card pulled, a reset): its journal holds
// committed changes the volume doesn't show yet, so the free map isn't the truth. Refused, with
// nothing erased; mounted once and let go, it is trimmed.
TEST(a_volume_with_a_log_is_refused_until_it_is_mounted_once) {
    fresh(HEADER_SECTORS);
    mount_or_die();
    CHECK_EQ(put("/pending", 2u << 20, 5), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, files[1].path), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);             // committed to the journal, not yet checkpointed
    static uint8_t *cut;
    if (!cut)
        cut = malloc(part_bytes);
    memcpy(cut, part(), part_bytes);            // the power goes here
    fs_unmount();
    memcpy(part(), cut, part_bytes);
    snapshot();
    trim_t t;
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_REFUSED);
    CHECK(strstr(t.why, "sd mount") != NULL);
    CHECK_EQ(fake.calls, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
    // Mounted once (the log replayed) and let go: now it trims, and the file kept is whole.
    attach();
    mount_or_die();
    CHECK(reads_as("/pending", 2u << 20, 5));
    fs_unmount();
    snapshot();
    read_bitmaps(part());
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    check_erased(&t, before, 1, 8192);
    attach();
    mount_or_die();
    CHECK(reads_as("/pending", 2u << 20, 5));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

static void poke(uint64_t byte_in_part, uint8_t v) {
    part()[byte_in_part] = v;
}

TEST(damaged_or_unfit_volumes_are_refused_before_anything_is_erased) {
    trim_t t;
    // The error flag.
    fresh(0);
    poke(1024 + 0x3A, part()[1024 + 0x3A] | 0x02);
    snapshot();
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_REFUSED);
    CHECK(strstr(t.why, "error flag") != NULL);
    // A group's descriptor with a free count its bitmap doesn't have.
    fresh(0);
    uint8_t *d0 = part() + 4096;
    d0[0x0C] = (uint8_t)(d0[0x0C] + 1);
    snapshot();
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_REFUSED);
    CHECK(strstr(t.why, "free blocks") != NULL);
    CHECK_EQ(fake.calls, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
    // A bitmap that shows the inode table's first block free (a damaged volume's).
    fresh(0);
    uint32_t itab = le32(part() + 4096 + 8), bmp = le32(part() + 4096);
    uint8_t *bm = part() + (uint64_t)bmp * 4096;
    bm[itab >> 3] &= (uint8_t)~(1u << (itab & 7));
    d0 = part() + 4096;
    d0[0x0C] = (uint8_t)(d0[0x0C] + 1);         // the count agrees with it
    snapshot();
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_REFUSED);
    CHECK(strstr(t.why, "own structures") != NULL);
    CHECK_EQ(fake.calls, 0);
    // The superblock copy's blocks shown free in group 1.
    fresh(0);
    d0 = part() + 4096 + 32;
    uint8_t *bm1 = part() + (uint64_t)le32(d0) * 4096;
    bm1[0] &= (uint8_t)~1u;
    d0[0x0C] = (uint8_t)(d0[0x0C] + 1);
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_REFUSED);
    // Not a volume of SOS's shape: no ext4 at all, then zeros where the table is.
    fresh(0);
    memset(part() + 1024, 0, 1024);
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_REFUSED);
    memset(volume_at(0), 0, 512);
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_REFUSED);
    CHECK_EQ(fake.calls, 0);
}

TEST(a_group_never_used_is_left_alone) {
    fresh(0);
    uint8_t *d1 = part() + 4096 + 32;
    d1[0x12] |= 0x02;                           // BLOCK_UNINIT on group 1
    snapshot();
    read_bitmaps(part());                       // leaves group 1 out of the free map
    trim_t t;
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(t.uninit_groups, 1);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    check_erased(&t, before, 1, 8192);
    for (unsigned i = 0; i < fake.nranges; i++)
        CHECK(fake.ranges[i].lba < part_start + 32768 * SPB);   // nothing in group 1
}

TEST(a_stop_partway_leaves_a_card_that_mounts_and_checks_clean) {
    fresh(HEADER_SECTORS);
    snapshot();
    read_bitmaps(part());
    trim_t t;
    setup_trim(&t, 2048, 2048);
    fake.stop_after = 3;
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_STOPPED);
    CHECK_EQ(fake.calls, 3);
    CHECK(t.next >= part_start);
    CHECK(t.erased_sectors > 0 && t.erased_sectors < t.erasable_sectors);
    check_erased(&t, before, 2048, 2048);
    mount_checks_and_writes();
    // Again, from the start, to the end.
    fresh(HEADER_SECTORS);
    snapshot();
    read_bitmaps(part());
    setup_trim(&t, 2048, 2048);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    check_erased(&t, before, 2048, 2048);
}

static bool yes_now(void *c) {
    (void)c;
    return true;
}

TEST(a_stop_in_the_survey_erases_nothing) {
    fresh(0);
    snapshot();
    trim_t t;
    setup_trim(&t, 1, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    t.stop = yes_now;
    CHECK_EQ(trim_survey(&t), TRIM_STOPPED);
    CHECK_EQ(fake.calls, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
}

TEST(a_card_that_fails_some_erases_is_tried_on_and_one_that_fails_all_is_given_up) {
    fresh(0);
    snapshot();
    read_bitmaps(part());
    trim_t t;
    setup_trim(&t, 1, 64);
    fake.fail_from = 2;
    fake.fail_count = 2;                        // two in a row: under the give-up
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    CHECK_EQ(t.failed_chunks, 2);
    CHECK(t.erased_chunks > 3);
    fresh(0);
    setup_trim(&t, 1, 64);
    fake.fail_from = 2;
    fake.fail_count = 1000;
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_FAILED);
    CHECK(t.gave_up);
    CHECK_EQ(t.failed_chunks, TRIM_GIVE_UP);
    CHECK_EQ(fake.calls, 1 + TRIM_GIVE_UP);
}

// The power goes before the Nth erase: the card as it is then mounts, e2fsck passes, and every
// file is whole. (An erase touches free blocks only, so every cut is a trim that stopped.)
TEST(a_power_cut_at_any_erase_leaves_a_volume_that_mounts_and_checks_clean) {
    static const unsigned cuts[] = { 1, 2, 3, 7, 20, 60 };
    static uint8_t *copy;
    if (!copy)
        copy = malloc(part_bytes);
    for (unsigned k = 0; k < sizeof cuts / sizeof cuts[0]; k++) {
        fresh(HEADER_SECTORS);
        trim_t t;
        setup_trim(&t, 2048, 256);
        fake.cut_at = cuts[k];
        fake.cut_copy = copy;
        fake.fill = -1;
        CHECK_EQ(trim_check(&t), TRIM_OK);
        CHECK_EQ(trim_survey(&t), TRIM_OK);
        CHECK_EQ(trim_erase(&t), TRIM_OK);
        CHECK(fake.calls >= cuts[k]);
        memcpy(part(), copy, part_bytes);       // the card as the cut left it
        mount_checks_and_writes();
    }
}

// A chunk the card doesn't finish in its own time: the erase call answers ABORT, and the job
// stops there and then: no further chunk is asked, and what was erased is free blocks only, so
// the card mounts and checks clean.
TEST(an_erase_that_outlasts_the_card_aborts_the_job_at_once) {
    fresh(HEADER_SECTORS);
    snapshot();
    read_bitmaps(part());
    trim_t t;
    setup_trim(&t, 2048, 2048);
    fake.abort_at = 4;
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_FAILED);
    CHECK(t.aborted);
    CHECK(!t.gave_up);
    CHECK_EQ(fake.calls, 4);                    // none after the abort
    CHECK_EQ(t.erased_chunks, 3);
    CHECK_EQ(t.failed_chunks, 1);
    CHECK(t.next >= part_start);
    check_erased(&t, before, 2048, 2048);
    // A first chunk that aborts erases nothing at all.
    fresh(0);
    snapshot();
    setup_trim(&t, 1, 8192);
    fake.abort_at = 1;
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(trim_erase(&t), TRIM_FAILED);
    CHECK(t.aborted);
    CHECK_EQ(fake.calls, 1);
    CHECK_EQ(t.erased_sectors, 0);
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
    mount_checks_and_writes();
}

// Ten groups, so that every group with a copy of the superblock and the descriptors that a
// sparse_super volume has (1, 3, 5, 7, 9) is there: files across the first groups, one of them
// removed, so free runs lie against the copies' blocks; a trim of it erases free blocks only
// and the volume checks clean; a bitmap that shows a copy's first block free is refused.
TEST(a_volume_of_ten_groups_keeps_every_superblock_copy) {
    free(golden);
    golden = NULL;
    part_bytes = BIG_BYTES;
    lay_out(HEADER_SECTORS);
    attach();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_or_die();
    populate();
    CHECK_EQ(put("/big1", 700u << 20, 31), FS_OK);
    CHECK_EQ(put("/big2", 100u << 20, 32), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/big1"), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    snapshot();
    read_bitmaps(part());
    uint32_t groups = (uint32_t)(part_bytes / 4096 / 32768);
    CHECK_EQ(groups, 10);
    trim_t t;
    setup_trim(&t, 2048, 8192);
    CHECK_EQ(trim_check(&t), TRIM_OK);
    CHECK_EQ(t.groups, 10);
    CHECK_EQ(trim_survey(&t), TRIM_OK);
    CHECK_EQ(t.free_sectors, (uint64_t)free_blocks * SPB);
    CHECK_EQ(trim_erase(&t), TRIM_OK);
    check_erased(&t, before, 2048, 8192);
    // Not one range touches a copy's superblock or descriptor block.
    for (unsigned i = 0; i < fake.nranges; i++) {
        uint64_t blk0 = (fake.ranges[i].lba - part_start) / SPB;
        uint64_t blk1 = (fake.ranges[i].lba + fake.ranges[i].n - part_start) / SPB;
        for (uint32_t g = 1; g < 10; g += 2)
            CHECK(blk1 <= (uint64_t)g * 32768 || blk0 >= (uint64_t)g * 32768 + 2);
    }
    mount_checks_and_writes();
    // Each copy's blocks shown free (a damaged volume): refused, nothing erased.
    snapshot();
    for (uint32_t g = 1; g < 10; g += 2) {
        uint8_t *d = part() + 4096 + g * 32;
        uint8_t *bm = part() + (uint64_t)le32(d) * 4096;
        uint8_t was_bm = bm[0], was_free = d[0x0C];
        bm[0] &= (uint8_t)~1u;
        d[0x0C] = (uint8_t)(was_free + 1);
        setup_trim(&t, 2048, 8192);
        CHECK_EQ(trim_check(&t), TRIM_OK);
        CHECK_EQ(trim_survey(&t), TRIM_REFUSED);
        CHECK(strstr(t.why, "own structures") != NULL);
        CHECK_EQ(fake.calls, 0);
        bm[0] = was_bm;
        d[0x0C] = was_free;
    }
    CHECK_EQ(memcmp(before, card, (size_t)card_sectors * 512), 0);
    part_bytes = SMALL_BYTES;                   // the later cases' size, should any come
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    srand(1);
    make_volume();
    RUN(only_free_blocks_are_erased_and_the_card_goes_on_working);
    RUN(random_bytes_in_the_erased_blocks_do_no_harm);
    RUN(zeros_in_the_erased_blocks_do_no_harm);
    RUN(an_encrypted_layout_keeps_the_header_and_aligns_to_the_unit);
    RUN(a_unit_larger_than_every_run_erases_nothing);
    RUN(the_survey_lists_the_first_ranges_and_counts_the_rest);
    RUN(a_file_removed_just_before_the_unmount_is_trimmed);
    RUN(a_volume_with_a_log_is_refused_until_it_is_mounted_once);
    RUN(damaged_or_unfit_volumes_are_refused_before_anything_is_erased);
    RUN(a_group_never_used_is_left_alone);
    RUN(a_stop_partway_leaves_a_card_that_mounts_and_checks_clean);
    RUN(a_stop_in_the_survey_erases_nothing);
    RUN(a_card_that_fails_some_erases_is_tried_on_and_one_that_fails_all_is_given_up);
    RUN(a_power_cut_at_any_erase_leaves_a_volume_that_mounts_and_checks_clean);
    RUN(an_erase_that_outlasts_the_card_aborts_the_job_at_once);
    RUN(a_volume_of_ten_groups_keeps_every_superblock_copy);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
