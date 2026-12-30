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
static bool stated_hash;                // or a name "h<6 hex digits>..." says its hash itself
int __real_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor);
int __wrap_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor);
int __wrap_ext2_htree_hash(const char *name, int len, const uint32_t *seed, int version,
                           uint32_t *major, uint32_t *minor) {
    int r = __real_ext2_htree_hash(name, len, seed, version, major, minor);
    if (weak_hash)
        *major &= weak_hash;
    if (stated_hash && len > 6 && name[0] == 'h') {
        char hex[7] = { 0 };
        memcpy(hex, name + 1, 6);
        *major = (uint32_t)strtoul(hex, NULL, 16) << 8;
        *minor = 0;
    }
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

// A directory of several blocks, whose names say their hashes: ROW names in the order of their
// hashes, then `more` between name `t` and the next one, in the block that holds those two.
#define ROW 180u
static const char *stated(unsigned hash, unsigned n) {
    memset(path, 'x', sizeof(path));
    snprintf(path, sizeof(path), "/d/h%06x", hash);
    path[10] = 'x';
    path[3 + n] = 0;
    return path;
}
static unsigned hash_of(unsigned i, unsigned t) {
    return i < ROW ? 0x1000 * (i + 1) : 0x1000 * (t + 1) + 0x10 * (i - ROW + 1);
}
static fs_err_t make_stated(unsigned hash, unsigned n) {
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, stated(hash, n), FS_O_WRITE | FS_O_CREATE);
    return e == FS_OK ? fs_close(&f) : e;
}
static uint64_t dir_size(void) {
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    const uint64_t size = fs_dir_size(&d);
    fs_closedir(&d);
    return size;
}
static void several(unsigned t, unsigned more) {
    start(&ext4_format_default, 0);
    for (unsigned i = 0; i < ROW + more; i++)
        CHECK_EQ(make_stated(hash_of(i, t), 100), FS_OK);
}

// One of several blocks, filled and then thinned evenly, and a long name for it: the names in the
// other blocks are found as before.
TEST(a_long_name_among_gaps_in_one_of_several_blocks) {
    stated_hash = true;
    for (unsigned t = 9; t < ROW; t += 34) {
        // How many more names the block takes before it is divided.
        several(t, 0);
        const uint64_t size = dir_size();
        CHECK(size >= 6 * 4096);
        unsigned more = 0;
        while (more < 40 && dir_size() == size)
            CHECK_EQ(make_stated(hash_of(ROW + more++, t), 100), FS_OK);
        CHECK(more > 2 && more < 40);
        fs_unmount();

        several(t, --more);
        CHECK_EQ(dir_size(), size);
        static bool there[ROW + 40];
        unsigned want = 1;
        for (unsigned i = 0; i < ROW + more; i++) {
            there[i] = (i < ROW ? i : i - ROW) % 3 == 0 || i == ROW + more - 1;
            want += there[i];
            if (!there[i])
                CHECK_EQ(fs_remove(&FS_USER, stated(hash_of(i, t), 100)), FS_OK);
        }
        const unsigned added = 0x1000 * (t + 1) + 1;
        CHECK_EQ(make_stated(added, 220), FS_OK);
        CHECK_EQ(dir_size(), size + 4096);      // (the block was divided for it)

        static char out[4096];
        fs_stat_t st;
        for (int again = 0; again < 2; again++) {
            for (unsigned i = 0; i < ROW + more; i++)
                CHECK_EQ(fs_stat(&FS_USER, stated(hash_of(i, t), 100), &st),
                         there[i] ? FS_OK : FS_NOENT);
            CHECK_EQ(fs_stat(&FS_USER, stated(added, 220), &st), FS_OK);
            CHECK_EQ(listed(), want);
            fs_unmount();
            CHECK_EQ(ramdisk_check(&rd, true, out, sizeof(out)), 0);
            mount_it();
        }
        for (unsigned i = 0; i < ROW + more; i++)
            if (there[i])
                CHECK_EQ(fs_remove(&FS_USER, stated(hash_of(i, t), 100)), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, stated(added, 220)), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
        fs_unmount();
    }
    stated_hash = false;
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

// Every name of one hash: when as many leaves are full of them as a look-up follows, the directory
// takes no more, before anything has changed; the names there are stay.
static const char *long_name(const char *dir, unsigned i) {
    static char paths[2][300];
    static unsigned turn;
    char *p = paths[turn++ % 2];
    const int n = snprintf(p, 300, "%s/%05u", dir, i);
    memset(p + n, 'y', 240);
    p[n + 240] = 0;
    return p;
}
static fs_err_t put(const char *to) {
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, to, FS_O_WRITE | FS_O_CREATE);
    return e == FS_OK ? fs_close(&f) : e;
}
TEST(a_hash_with_no_more_room) {
    start(&ext4_format_small, 0x80000000u);
    CHECK_EQ(fs_mkdir(&FS_USER, "/o"), FS_OK);
    CHECK_EQ(put("/o/file"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/o/dir"), FS_OK);
    unsigned n = 0;
    fs_err_t e = FS_OK;
    for (unsigned i = 0; i < 8000 && e == FS_OK; i++) {
        e = put(long_name("/d", i));
        n += e == FS_OK;
    }
    CHECK_EQ(e, FS_NOSPC);
    CHECK(n > 1000);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(listed(), n);
    unsigned found = 0, taken = 0;
    fs_stat_t st;
    for (unsigned i = 0; i < n; i += 11)
        found += fs_stat(&FS_USER, long_name("/d", i), &st) == FS_OK;
    CHECK_EQ(found, (n + 10) / 11);
    // Names of either hash: half of them have the full one, whatever call brings them.
    for (unsigned i = 0; i < 40; i++) {
        const char *to = long_name("/d", 9000 + i);
        e = i % 4 == 0 ? put(to) : i % 4 == 1 ? fs_mkdir(&FS_USER, to)
            : i % 4 == 2 ? fs_rename(&FS_USER, "/o/file", to, 0)
                         : fs_rename(&FS_USER, "/o/dir", to, 0);
        CHECK(e == FS_OK || e == FS_NOSPC);
        taken += e == FS_OK;
        if (e == FS_OK && i % 4 >= 2)           // back, for the next one
            CHECK_EQ(fs_rename(&FS_USER, to, i % 4 == 2 ? "/o/file" : "/o/dir", 0), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    }
    CHECK(taken > 0 && taken < 40);
    // A file in place of one of them: refused as well, or done; and the old one stays or goes.
    for (unsigned i = 0; i < 12; i++) {
        CHECK_EQ(put("/o/new"), FS_OK);
        e = fs_rename(&FS_USER, "/o/new", long_name("/d", i), FS_RENAME_REPLACE);
        CHECK(e == FS_OK || e == FS_NOSPC);
        CHECK_EQ(fs_stat(&FS_USER, long_name("/d", i), &st), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    }
    CHECK_EQ(fs_remove(&FS_USER, long_name("/d", 0)), FS_OK);
    fs_unmount();
}

// Two hashes next to each other, both with many leaves: each has its own counted.
static void two_long_hashes(bool second_first) {
    enum { A = 500, B = 1500, OTHER = 60 };
    char name[300];
    start(&ext4_format_small, 0);
    stated_hash = true;
    unsigned made = 0;
    for (unsigned i = 0; i < A + B + OTHER; i++) {
        const bool a = second_first ? i >= B : i < A;
        const unsigned hash = i >= A + B ? 0x100000u + i : a ? 0x800000u : 0x800001u;
        const int n = snprintf(name, sizeof name, "/d/h%06x%05u", hash, i);
        memset(name + n, 'y', 240);
        name[n + 240] = 0;
        fs_err_t e = put(name);
        CHECK(e == FS_OK || e == FS_NOSPC);     // one hash may have all the leaves it can
        made += e == FS_OK;
    }
    CHECK(made > 1300);
    CHECK_EQ(listed(), made);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    stated_hash = false;
    fs_unmount();
}
TEST(two_hashes_with_many_leaves_each) {
    two_long_hashes(false);
    two_long_hashes(true);
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    if (!ramdisk_open(&rd, BYTES))
        return 1;
    RUN(a_long_name_among_gaps);
    RUN(a_long_name_among_empty_entries);
    RUN(a_long_name_among_gaps_in_one_of_several_blocks);
    RUN(names_of_every_length_come_and_go);
    RUN(names_that_share_a_hash_come_and_go);
    RUN(a_hash_with_no_more_room);
    RUN(two_hashes_with_many_leaves_each);
)
