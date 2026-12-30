// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One directory whose names come and go, of every length from 1 to 255 bytes: how the ext4 library
// divides a full block of its index (lib/lwext4/src/ext4_dir_idx.c, ext4_dir_dx_split_data()).
// After each round every name is there once, by the listing and by itself, and SOS's check and
// e2fsck find nothing.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define BYTES (32u << 20)
#define NAMES 1200u

static ramdisk_t rd;
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }
static const ext4_format_params_t *params;

// The names' hash cut to the bits kept here (0: the real one), so that many names share one.
static uint32_t weak_hash;
int __real_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor);
int __wrap_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor);
int __wrap_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor) {
    int r = __real_ext2_htree_hash(name, len, seed, version, major, minor);
    if (weak_hash)
        *major &= weak_hash;
    return r;
}

static void attach(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
}
static void mount_it(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    attach();
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);
}

static uint32_t rnd;
static uint32_t rand_below(uint32_t n) {
    rnd ^= rnd << 13;
    rnd ^= rnd >> 17;
    rnd ^= rnd << 5;
    return rnd % n;
}

// The names there are: name i has len[i] bytes (0: it isn't there).
static uint8_t len[NAMES];
static char path[3 + 255 + 1];
static const char *path_of(unsigned i, unsigned n) {
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    memcpy(path, "/d/", 3);
    memset(path + 3, 'x', n);
    unsigned v = i;                         // the number at the end, as many digits as fit
    for (unsigned k = 0; k < n && k < 3; k++, v /= 36)
        path[3 + n - 1 - k] = digits[v % 36];
    path[3 + n] = 0;
    return path;
}
static fs_err_t make(unsigned i, unsigned n) {
    // One and two bytes hold small numbers only.
    if (n < 3 && i >= (n == 1 ? 36u : 1296u))
        n = 3;
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, path_of(i, n), FS_O_WRITE | FS_O_CREATE);
    if (e == FS_OK)
        e = fs_close(&f);
    if (e == FS_OK)
        len[i] = (uint8_t)n;
    return e;
}
static fs_err_t drop(unsigned i) {
    fs_err_t e = fs_remove(&FS_USER, path_of(i, len[i]));
    if (e == FS_OK)
        len[i] = 0;
    return e;
}

static void start(const ext4_format_params_t *p, uint32_t weak) {
    params = p;
    weak_hash = weak;
    memset(len, 0, sizeof(len));
    memset(rd.image, 0, rd.bytes);
    attach();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_it();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
}

static unsigned listed(void) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    fs_err_t e;
    while ((e = fs_readdir(&d, &st)) == FS_OK && st.name[0])
        n++;
    CHECK_EQ(e, FS_OK);
    fs_closedir(&d);
    return n;
}

// Every name once, and no other; the volume sound.
static bool all_well(void) {
    static char out[4096];
    fs_stat_t st;
    unsigned want = 0, found = 0;
    for (unsigned i = 0; i < NAMES; i++)
        if (len[i]) {
            want++;
            found += fs_stat(&FS_USER, path_of(i, len[i]), &st) == FS_OK;
        }
    CHECK_EQ(found, want);
    const unsigned n = listed();
    CHECK_EQ(n, want);
    fs_unmount();
    int bad = 0;
    if (!weak_hash) {                       // (e2fsck knows only the real hash)
        if (params == &ext4_format_default) {   // (SOS's check takes blocks of 4 KB only)
            bad = ramdisk_check(&rd, true, out, sizeof(out));
            if (bad)
                printf("sd check: %d\n%.600s\n", bad, out);
            CHECK_EQ(bad, 0);
        }
        if (!bad && ramdisk_have_e2fsck()) {
            bad = ramdisk_e2fsck(&rd, out, sizeof(out));
            if (bad)
                printf("e2fsck: %d\n%.600s\n", bad, out);
            CHECK_EQ(bad, 0);
        }
    }
    mount_it();
    return found == want && n == want && !bad;
}

// Then every name removed: the directory is empty, for rmdir too.
static void empty_it(void) {
    for (unsigned i = 0; i < NAMES; i++)
        if (len[i])
            CHECK_EQ(drop(i), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    fs_unmount();
}

// A block with few names left and no gap long enough for the new one.
TEST(a_long_name_among_gaps) {
    for (int small = 0; small <= 1; small++)
        for (unsigned keep = 2; keep <= 4; keep++) {
            start(small ? &ext4_format_small : &ext4_format_default, 0);
            const unsigned n = small ? 9 : 37;
            for (unsigned i = 0; i < n; i++)
                CHECK_EQ(make(i, 100), FS_OK);
            for (unsigned i = 0; i < n; i++)
                if (i % keep)
                    CHECK_EQ(drop(i), FS_OK);
            CHECK_EQ(make(500, 220), FS_OK);
            CHECK(all_well());
            CHECK_EQ(make(501, 255), FS_OK);
            CHECK(all_well());
            empty_it();
        }
}

// A block whose names were all cleared where they are, as e2fsck does with names of inodes that are
// gone: it has only empty entries, none long enough for the new name.
TEST(a_long_name_among_empty_entries) {
    for (int small = 0; small <= 1; small++) {
        start(small ? &ext4_format_small : &ext4_format_default, 0);
        const unsigned n = small ? 9 : 37;
        for (unsigned i = 0; i < n; i++)
            CHECK_EQ(make(i, 100), FS_OK);
        fs_unmount();
        unsigned cleared = 0;
        for (uint8_t *e = rd.image; e + 108 <= rd.image + rd.bytes; e += 4)
            if (e[6] == 100 && e[7] == 1 && e[8] == 'x' && !memcmp(e + 8, e + 9, 96)) {
                memset(e, 0, 4);
                cleared++;
            }
        CHECK(cleared >= n);
        memset(len, 0, sizeof(len));
        mount_it();
        CHECK_EQ(listed(), 0);
        CHECK_EQ(make(500, 220), FS_OK);
        CHECK_EQ(make(501, 255), FS_OK);
        CHECK_EQ(make(502, 3), FS_OK);
        CHECK_EQ(listed(), 3);
        empty_it();
    }
}

static unsigned some_length(unsigned kind) {
    switch (kind % 4) {
    case 0: return 1 + rand_below(255);
    case 1: return 1 + rand_below(24);
    case 2: return rand_below(6) ? 3 + rand_below(9) : 200 + rand_below(56);
    default: return rand_below(2) ? 255 : 3;
    }
}

static void rounds(const ext4_format_params_t *p, uint32_t weak, uint32_t seed, unsigned n) {
    rnd = seed * 2654435761u + 1;
    start(p, weak);
    for (unsigned round = 0; round < n; round++) {
        // Grows and shrinks by turns; the kind of names changes with the round.
        const unsigned grow = round % 3 == 2 ? 2 : 7;
        for (unsigned k = 0; k < 250; k++) {
            const unsigned i = rand_below(NAMES);
            if (len[i])
                CHECK_EQ(rand_below(10) >= grow || rand_below(3) == 0 ? drop(i) : FS_OK, FS_OK);
            else if (rand_below(10) < grow)
                CHECK_EQ(make(i, some_length(seed + round)), FS_OK);
        }
        if (!all_well()) {
            printf("seed %u, round %u\n", (unsigned)seed, round);
            return;
        }
    }
    empty_it();
}

TEST(names_of_every_length_come_and_go) {
    for (uint32_t seed = 1; seed <= 12; seed++)
        rounds(seed % 2 ? &ext4_format_default : &ext4_format_small, 0, seed, 9);
}

// Many names with the same hash: they fill more than a block, and go on in the next.
TEST(names_that_share_a_hash_come_and_go) {
    static const uint32_t bits[] = { 0x80000000u, 0xC0000000u, 0xF8000000u, 0x00000002u };
    for (uint32_t seed = 1; seed <= 12; seed++)
        rounds(seed % 2 ? &ext4_format_default : &ext4_format_small, bits[seed % 4], seed, 6);
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    if (!ramdisk_open(&rd, BYTES))
        return 1;
    RUN(a_long_name_among_gaps);
    RUN(a_long_name_among_empty_entries);
    RUN(names_of_every_length_come_and_go);
    RUN(names_that_share_a_hash_come_and_go);
)
