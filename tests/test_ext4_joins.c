// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Files with holes and unwritten ranges, made by e2fsprogs' debugfs on a volume of SOS's, and
// writes to them through the file layer: which blocks an extent joins (lib/lwext4's
// ext4_extent.c). A plain copy says what the file has to read, at once, after another mount, and
// by debugfs; e2fsck says whether the volume is sound.
// Built twice: with JOINS_DEEP for long files, whose extents fill a tree of up to two levels.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#ifdef JOINS_DEEP
#define BYTES (64u << 20)
#define BLOCKS 8192u                    // the longest file here
#define NAME "ext4-joins-deep"
#else
#define BYTES (16u << 20)
#define BLOCKS 160u
#define NAME "ext4-joins"
#endif
#define IMAGE NAME ".img"
#define CMDS NAME ".cmds"
#define HOST NAME ".host"
#define DUMP NAME ".dump"
#define FILLER NAME ".filler"

static ramdisk_t rd;
static uint32_t bs;
static uint8_t want[BLOCKS * 4096], got[BLOCKS * 4096 + 1], buf[BLOCKS * 4096];
static size_t want_size;
static uint32_t filler = 8;             // the free blocks before the file's first
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

static void mount_it(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);
}

static void put_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(data, 1, len, f) == len);
    if (f)
        fclose(f);
}

// debugfs on the volume, which isn't mounted.
static void debugfs(const char *cmds) {
    put_file(IMAGE, rd.image, rd.bytes);
    put_file(CMDS, cmds, strlen(cmds));
    CHECK_EQ(system("debugfs -w -f " CMDS " " IMAGE " >/dev/null 2>&1"), 0);
    FILE *f = fopen(IMAGE, "rb");
    CHECK(f && fread(rd.image, 1, rd.bytes, f) == rd.bytes);
    if (f)
        fclose(f);
    unlink(IMAGE);
    unlink(CMDS);
}

static void sound(void) {
    static char out[4096];
    const int bad = ramdisk_e2fsck(&rd, out, sizeof(out));
    if (bad)
        printf("e2fsck: %d\n%.600s\n", bad, out);
    CHECK_EQ(bad, 0);
}

// The volume's free blocks, by its superblock.
static uint32_t blocks_free(void) {
    uint32_t n;
    memcpy(&n, rd.image + 1024 + 12, sizeof(n));
    return n;
}
static uint32_t free_blocks;            // of the volume without the file

// /u with what `want` holds: the blocks of `data` written, the rest holes, and then what `more`
// (debugfs commands) does to it. The blocks before its first on the volume are free.
static void make(const ext4_format_params_t *params, const bool data[BLOCKS], const char *more) {
    bs = params->block_size;
    CHECK(ramdisk_open(&rd, BYTES));
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    free_blocks = blocks_free();

    memset(buf, 'f', filler * bs);
    put_file(FILLER, buf, filler * bs);
    FILE *f = fopen(HOST, "wb");
    for (uint32_t i = 0; f && i < BLOCKS; i++)
        if (data[i]) {
            fseek(f, (long)(i * bs), SEEK_SET);
            CHECK_EQ(fwrite(want + i * bs, 1, bs, f), bs);
        }
    CHECK(f && fflush(f) == 0 && ftruncate(fileno(f), (off_t)want_size) == 0);
    if (f)
        fclose(f);
    char cmds[2048];
    snprintf(cmds, sizeof(cmds), "write " FILLER " old\nwrite " HOST " u\nrm old\n%s"
             "set_inode_field u size %zu\n", more, want_size);
    debugfs(cmds);
    unlink(FILLER);
    unlink(HOST);
    sound();
    mount_it();
}

// `len` bytes at `at`, in the file and in the copy.
static void put(size_t at, size_t len, int fill) {
    fs_file_t f;
    size_t n = 0;
    memset(buf, fill, len);
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/u", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&f, at), FS_OK);
    CHECK_EQ(fs_write(&f, buf, len, &n), FS_OK);
    CHECK_EQ(n, len);
    CHECK_EQ(fs_close(&f), FS_OK);
    memset(want + at, fill, len);
    if (at + len > want_size)
        want_size = at + len;
}

static bool reads_right(void) {
    fs_file_t f;
    size_t n = 0;
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/u", FS_O_READ), FS_OK);
    CHECK_EQ(fs_read(&f, got, sizeof(got), &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    return n == want_size && memcmp(got, want, n) == 0;
}

static void finish(void) {
    CHECK(reads_right());
    // A new file's blocks are its own.
    fs_file_t f;
    size_t n = 0;
    memset(buf, 'z', 20 * bs);
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/z", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&f, buf, 20 * bs, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_unmount();
    sound();
    debugfs("dump u " DUMP "\n");
    FILE *h = fopen(DUMP, "rb");
    n = h ? fread(got, 1, sizeof(got), h) : 0;
    if (h)
        fclose(h);
    unlink(DUMP);
    CHECK(n == want_size && memcmp(got, want, n) == 0);
    mount_it();
    CHECK(reads_right());
    CHECK_EQ(fs_remove(&FS_ROOT, "/u"), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/z"), FS_OK);
    bool more = true;
    for (int i = 0; more && i < 2000; i++)
        CHECK_EQ(fs_background(&more), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    sound();
    const uint32_t kept = free_blocks - blocks_free();      // the removal directory's, or none
    CHECK(kept == 0 || kept == 2);
    ramdisk_close(&rd);
}

static const ext4_format_params_t *const sizes[] = { &ext4_format_default, &ext4_format_small };

static void begin(uint32_t block, size_t blocks) {
    bs = block;
    memset(want, 0, sizeof(want));
    want_size = blocks * block;
}

static uint32_t seed;
static uint32_t rnd(uint32_t below) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % below;
}

#ifndef JOINS_DEEP
// Writes beside an unwritten range of blocks 0 to 15, or of 8 to 23, in a file of `size` blocks.
// Each write: its place in blocks (-1: the file's end) and bytes after it, and its length.
TEST(writes_beside_an_unwritten_range) {
    static const struct {
        unsigned from, to, size;
        struct { int block; unsigned extra, blocks, bytes; } w[3];
    } cases[] = {
        { 0, 15, 16, { { -1, 0, 1, 0 }, { -1, 0, 0, 10 }, { -1, 0, 0, 10 } } },
        { 0, 15, 16, { { -1, 0, 0, 10 }, { -1, 0, 0, 10 } } },
        { 0, 15, 16, { { -1, 0, 10, 0 } } },
        { 0, 15, 0,  { { -1, 0, 3, 0 }, { -1, 0, 0, 10 } } },
        { 0, 15, 0,  { { -1, 0, 20, 0 }, { -1, 0, 0, 10 } } },
        { 0, 15, 8,  { { -1, 0, 1, 0 }, { -1, 0, 0, 10 } } },
        { 0, 15, 32, { { 16, 0, 1, 0 } } },
        { 0, 15, 32, { { 17, 0, 1, 0 }, { 16, 5, 0, 10 } } },
        { 8, 23, 24, { { 7, 0, 1, 0 } } },
        { 8, 23, 24, { { 7, 3, 0, 9 }, { 6, 0, 1, 0 }, { 8, 0, 1, 0 } } },
        { 0, 15, 16, { { 5, 3, 0, 10 }, { 5, 30, 0, 10 }, { 15, 0, 1, 0 } } },
        { 0, 15, 16, { { 15, 0, 1, 0 }, { -1, 0, 1, 0 } } },
    };
    static const bool none[BLOCKS];
    for (unsigned s = 0; s < 2; s++)
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            begin(sizes[s]->block_size, cases[c].size);
            char more[64];
            snprintf(more, sizeof(more), "fallocate u %u %u\n", cases[c].from, cases[c].to);
            make(sizes[s], none, more);
            for (int i = 0; i < 3; i++) {
                const size_t len = cases[c].w[i].blocks * bs + cases[c].w[i].bytes;
                const int block = cases[c].w[i].block;
                if (len)
                    put(block < 0 ? want_size : (size_t)block * bs + cases[c].w[i].extra, len,
                        'a' + i);
            }
            finish();
        }
}

// Written blocks 8 to 15, each with a letter of its own, and writes before them.
TEST(writes_before_the_first_block) {
    static const struct { unsigned at, len; } parts[] = { { 0, 1 }, { 1, 0 } };
    for (unsigned s = 0; s < 2; s++)
        for (unsigned back = 1; back <= 8; back++)
            for (unsigned p = 0; p < 2; p++) {
                begin(sizes[s]->block_size, 16);
                bool data[BLOCKS] = { false };
                for (unsigned i = 8; i < 16; i++) {
                    data[i] = true;
                    memset(want + i * bs, 'A' + (int)i - 8, bs);
                }
                make(sizes[s], data, "");
                for (unsigned i = 1; i <= back; i++)    // one after the other, towards the front
                    put((8 - i) * bs + (parts[p].at ? 100 : 0), parts[p].len ? bs : 50,
                        '0' + (int)i);
                finish();
            }
}

// More extents than the inode holds: the first block of a leaf moves, and the key above it.
TEST(writes_before_the_first_block_of_a_leaf) {
    for (unsigned s = 0; s < 2; s++) {
        begin(sizes[s]->block_size, BLOCKS);
        bool data[BLOCKS] = { false };
        for (unsigned i = 4; i < BLOCKS; i += 2) {
            data[i] = true;
            memset(want + i * bs, 1 + (int)i, bs);
        }
        make(sizes[s], data, "");
        for (unsigned i = 3; i-- > 0; )
            put((i + 1) * bs, bs, 'a' + (int)i);
        put(0, 10, 'x');
        finish();
    }
}

TEST(writes_at_random_places) {
    for (uint32_t round = 0; round < 80; round++) {
        seed = 0x9E3779B9u * (round + 1);
        const ext4_format_params_t *params = sizes[round % 2];
        const uint32_t blocks = 8 + rnd(BLOCKS - 40);
        begin(params->block_size, blocks);
        want_size -= rnd(2) ? rnd(bs) : 0;
        bool data[BLOCKS] = { false };
        const uint32_t run = 1 + rnd(12);               // how long a stretch is, about
        bool on = false;
        for (uint32_t i = rnd(12); i < blocks; i++) {
            if (rnd(run) == 0)
                on = !on;
            data[i] = on && i * bs < want_size;
            if (data[i])
                memset(want + i * bs, 1 + (int)rnd(255), bs);
        }
        memset(want + want_size, 0, sizeof(want) - want_size);
        char more[512] = "";
        uint32_t edges[10], n_edges = 0;                // the blocks beside each unwritten range
        for (uint32_t i = rnd(5), at = 0; i; i--) {
            const uint32_t from = rnd(blocks + 8), to = from + rnd(20);
            at += (uint32_t)snprintf(more + at, sizeof(more) - at, "fallocate u %u %u\n", from, to);
            edges[n_edges++] = from ? from - 1 : 0;
            edges[n_edges++] = to + 1;
        }
        make(params, data, more);
        for (int i = 0; i < 25; i++) {
            size_t at = rnd(4) ? rnd((uint32_t)want_size + 1) : want_size;
            size_t len = rnd(2) ? 1 + rnd(100) : (1 + rnd(4)) * bs;
            const size_t edge = n_edges ? edges[rnd(n_edges)] * bs : SIZE_MAX;
            if (rnd(3) == 0 && edge <= want_size)
                at = edge;
            if (rnd(2))
                at -= at % bs;
            if (at + len > sizeof(want) * bs / 4096)
                continue;
            put(at, len, 1 + (int)rnd(255));
            CHECK(reads_right());
        }
        const int before = test_failures;
        finish();
        if (test_failures != before)
            printf("round %u\n", (unsigned)round);
    }
}

// Block 5 of 12 is a hole, and the blocks on both sides lie next to it on the volume: a write there
// can join either side, both, or none, by which of them are written.
TEST(a_hole_between_two_extents) {
    for (unsigned s = 0; s < 2; s++)
        for (unsigned unwritten = 0; unwritten < 4; unwritten++) {
            begin(sizes[s]->block_size, 12);
            bool data[BLOCKS] = { false };
            for (unsigned i = 0; i < 12; i++) {
                data[i] = true;                 // all of it, so that it lies in one piece
                memset(want + i * bs, 'A' + (int)i, bs);
            }
            char more[160] = "punch u 5 5\n";
            if (unwritten & 1)
                strcat(more, "punch u 0 4\nfallocate u 0 4\n");
            if (unwritten & 2)
                strcat(more, "punch u 6 11\nfallocate u 6 11\n");
            make(sizes[s], data, more);
            memset(want + 5 * bs, 0, bs);
            if (unwritten & 1)
                memset(want, 0, 5 * bs);
            if (unwritten & 2)
                memset(want + 6 * bs, 0, 6 * bs);
            put(5 * bs, bs, 'm');
            CHECK(reads_right());
            put(4 * bs + 7, 9, 'n');
            put(6 * bs + 7, 9, 'o');
            finish();
        }
}
#else
// Every `step`th block from `first` to `blocks` written, `run` of them in a row.
static void stripes(const ext4_format_params_t *params, uint32_t first, uint32_t blocks,
                    uint32_t step, uint32_t run, const char *more, bool data[BLOCKS]) {
    begin(params->block_size, blocks);
    memset(data, 0, BLOCKS);
    for (uint32_t i = first; i < blocks; i++)
        if ((i - first) % step < run) {
            data[i] = true;
            memset(want + i * bs, 1 + (int)(i % 250), bs);
        }
    make(params, data, more);
}

// One block after the other before the first extent, in trees of one level and of two: with the
// place before it on the volume free, so that each joins, and with little of it.
TEST(writes_towards_the_front) {
    static const uint32_t ends[] = { 140, 600, 7000 };
    static bool data[BLOCKS];
    for (unsigned c = 0; c < 12; c++) {
        filler = c < 6 ? 110 : 8;
        stripes(sizes[c % 2], 100, ends[c / 2 % 3], 3, 2, "", data);
        for (uint32_t b = 100; b-- > 0; )
            put(b * bs, bs, 'a' + (int)(b % 20));
        finish();
    }
    filler = 8;
}

// All holes filled in random order, so that leaves fill up and divide.
TEST(holes_filled_in_any_order) {
    static bool data[BLOCKS];
    static uint32_t order[BLOCKS];
    for (uint32_t round = 1; round <= 4; round++) {
        seed = round * 0x9E3779B9u + 1;
        const ext4_format_params_t *params = sizes[round % 2];
        const uint32_t blocks = params->block_size == 1024 ? 6000 : 2400;
        char more[1024] = "";
        for (uint32_t i = 0, at = 0; round > 2 && i < 20; i++) {
            const uint32_t from = rnd(blocks - 40);
            at += (uint32_t)snprintf(more + at, sizeof(more) - at, "fallocate u %u %u\n", from,
                                     from + rnd(30));
        }
        stripes(params, round == 3 ? 1 : 200, blocks, round == 4 ? 3 : 2, 1, more, data);
        for (uint32_t i = 0; i < blocks; i++)
            order[i] = i;
        for (uint32_t i = blocks - 1; i > 0; i--) {
            const uint32_t j = rnd(i + 1), t = order[i];
            order[i] = order[j];
            order[j] = t;
        }
        for (uint32_t k = 0; k < blocks; k++) {
            const uint32_t i = order[k];
            if (data[i])
                continue;
            if (rnd(8) == 0)
                put(i * bs + rnd(bs - 20), 1 + rnd(19), 1 + (int)rnd(255));
            else
                put(i * bs, bs, 1 + (int)rnd(255));
            if (k % 997 == 0) {
                CHECK(reads_right());
                fs_unmount();
                sound();
                mount_it();
            }
            if (k % 331 == 0)
                put(want_size, rnd(3) * bs + 1, 'A');
        }
        finish();
    }
}
#endif

TEST_MAIN(
    if (!ramdisk_have_e2fsck() || system("debugfs -V >/dev/null 2>&1") != 0) {
        printf("no e2fsprogs here: nothing checked\n");
        return 0;
    }
#ifdef JOINS_DEEP
    RUN(writes_towards_the_front);
    RUN(holes_filled_in_any_order);
#else
    RUN(writes_beside_an_unwritten_range);
    RUN(writes_before_the_first_block);
    RUN(writes_before_the_first_block_of_a_leaf);
    RUN(writes_at_random_places);
    RUN(a_hole_between_two_extents);
#endif
)
