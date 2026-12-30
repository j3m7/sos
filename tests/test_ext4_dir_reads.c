// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory with an index of two levels, and a card that fails one read, or a heap that has no
// room once: the call says so, and the next one finds the directory as it was, index and all
// (lib/lwext4/src/ext4_dir_idx.c). Without its index a directory of this size can't be read.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4_errno.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define BYTES (16u << 20)
#define NAMES 420u                      // of 200 bytes and more, in blocks of 1 KB: over 124 leaves

static ramdisk_t rd;
static uint8_t *whole;                  // the image with the directory made
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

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

// The read that fails, counted from 1 since it was set; 0: none.
static uint64_t fail_read, reads;
static int (*real_bread)(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt);
static int bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    return ++reads == fail_read ? EIO : real_bread(bd, buf, blk, cnt);
}

static void mount_it(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = &ext4_format_small, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);
}

static char path[3 + 255 + 1];
static const char *path_of(unsigned i) {
    const unsigned n = 200 + i % 56;
    memcpy(path, "/d/", 3);
    memset(path + 3, 'x', n);
    char digits[8];
    snprintf(digits, sizeof digits, "%05u", i);
    memcpy(path + 3, digits, 5);
    path[3 + n] = 0;
    return path;
}
static fs_err_t create(unsigned i) {
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, path_of(i), FS_O_WRITE | FS_O_CREATE);
    return e == FS_OK ? fs_close(&f) : e;
}
static unsigned listed(fs_err_t *err) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    *err = fs_opendir(&d, &FS_USER, "/d");
    if (*err != FS_OK)
        return 0;
    while ((*err = fs_readdir(&d, &st)) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// The directory's index has two levels: a root (its limit is that of a block of 1 KB) says so.
static void two_levels(void) {
    unsigned n = 0;
    for (const uint8_t *b = rd.image; b < rd.image + rd.bytes; b += 1024)
        n += b[6] == 1 && b[8] == '.' && b[29] == 8 && b[32] == 124 && b[33] == 0 && b[30] == 1;
    CHECK(n > 0);
}

static void start(uint32_t weak) {
    weak_hash = weak;
    memset(rd.image, 0, rd.bytes);
    fail_read = 0;
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = &ext4_format_small, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_it();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    for (unsigned i = 0; i < NAMES; i++)
        CHECK_EQ(create(i), FS_OK);
    fs_unmount();
    memcpy(whole, rd.image, rd.bytes);
    two_levels();
}

// The directory after a call that failed: every name is there, by the listing and by itself.
static void as_before(unsigned more) {
    fs_err_t e;
    fs_stat_t st;
    fail_read = 0;
    ramdisk_alloc_fail_at = 0;
    CHECK_EQ(listed(&e), NAMES + more);
    CHECK_EQ(e, FS_OK);
    for (unsigned i = 0; i < NAMES; i += weak_hash ? 299 : 37)
        CHECK_EQ(fs_stat(&FS_USER, path_of(i), &st), FS_OK);
}

enum { LOOK_UP, MISS, CREATE, REMOVE, LIST, OPS };

// The call with its nth read (or allocation) failed; false: it made fewer.
static bool once(int op, unsigned name, uint64_t nth, bool memory) {
    memcpy(rd.image, whole, rd.bytes);
    mount_it();
    reads = 0;
    if (memory) {
        ramdisk_allocs = 0;
        ramdisk_alloc_fail_at = nth;
    } else {
        fail_read = nth;
    }
    fs_stat_t st;
    fs_err_t e = FS_OK;
    unsigned n = 0, more = 0;
    if (op == LOOK_UP)
        e = fs_stat(&FS_USER, path_of(name), &st);
    else if (op == MISS)
        e = fs_stat(&FS_USER, path_of(NAMES + name), &st);
    else if (op == CREATE)
        e = create(NAMES + name);
    else if (op == REMOVE)
        e = fs_remove(&FS_USER, path_of(name));
    else
        n = listed(&e);
    const bool reached = memory ? ramdisk_allocs >= nth : reads >= nth;
    fail_read = 0;
    ramdisk_alloc_fail_at = 0;
    // An answer is the right one, whatever failed: never "no such name" for one that is there, nor
    // the other way round.
    if (op == LOOK_UP || op == REMOVE)
        CHECK(e != FS_NOENT);
    if (op == MISS)
        CHECK(e != FS_OK && (reached || e == FS_NOENT));
    if (op == LIST && e == FS_OK)
        CHECK_EQ(n, NAMES);
    if (!reached && op != MISS)
        CHECK_EQ(e, FS_OK);

    // In the same mount, and after another one.
    if (op == LOOK_UP || op == MISS || op == LIST)
        as_before(0);
    fs_unmount();
    mount_it();
    if (op == CREATE)
        more = fs_stat(&FS_USER, path_of(NAMES + name), &st) == FS_OK;
    if (op == CREATE && e == FS_OK)
        CHECK_EQ(more, 1);
    if (op == REMOVE)
        more = fs_stat(&FS_USER, path_of(name), &st) == FS_OK ? 0 : ~0u;
    if (op == REMOVE && name % 37 == 0)     // as_before() looks this one up
        CHECK(false);
    as_before(more);
    fs_unmount();
    return reached;
}

static void sweep(const unsigned *names, unsigned n_names) {
    for (int op = 0; op < OPS; op++)
        for (int memory = 0; memory < 2; memory++)
            for (unsigned k = 0; k < (op == LIST ? 1 : n_names); k++) {
                // A listing reads every leaf, and a change takes many small pieces of memory: the
                // first ones, and then some.
                uint64_t nth = 1;
                while (once(op, names[k], nth, memory))
                    nth += nth <= 20 ? 1 : op == LIST ? 211 : 13;
                CHECK(nth > 1 || memory);
            }
}

TEST(a_failed_read_leaves_the_index) {
    static const unsigned names[] = { 1, 400 };
    start(0);
    sweep(names, 2);
}

// Every name has one of two hashes: a lookup goes from leaf to leaf, and from the first node of the
// index to the second.
TEST(a_failed_read_among_names_that_share_a_hash) {
    static const unsigned names[] = { 5 };
    start(0x80000000u);
    static const int ops[] = { LOOK_UP, MISS };
    for (unsigned o = 0; o < 2; o++) {
        uint64_t nth = 1;
        while (once(ops[o], names[0], nth, false))
            nth += nth <= 6 ? 1 : 29;
        CHECK(nth > 50);
    }
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    whole = malloc(BYTES);
    if (!whole || !ramdisk_open(&rd, BYTES))
        return 1;
    real_bread = rd.bd.bdif->bread;
    rd.bd.bdif->bread = bread;
    RUN(a_failed_read_leaves_the_index);
    RUN(a_failed_read_among_names_that_share_a_hash);
    free(whole);
)
