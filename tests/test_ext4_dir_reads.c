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

#include <ext4.h>
#include <ext4_dir.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_inode.h>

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

static void attach(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = &ext4_format_small, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
}

static void mount_it(void) {
    attach();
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
    attach();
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
    const fs_err_t why = memory ? FS_NOMEM : FS_IO;
    if (op == LOOK_UP || op == LIST)
        CHECK(e == FS_OK || (reached && e == why));
    if (op == MISS)
        CHECK(e == FS_NOENT || (reached && e == why));
    if (op == LOOK_UP || op == MISS || op == LIST)
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    if (op == REMOVE)
        CHECK(e != FS_NOENT);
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
    if (op == REMOVE) {
        const bool gone = fs_stat(&FS_USER, path_of(name), &st) == FS_NOENT;
        CHECK_EQ(gone, e == FS_OK);
        more = gone ? ~0u : 0;
    }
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
            // The step from the first node to the second is among 40 to 60.
            nth += nth <= 6 || (o == 0 && nth >= 40 && nth <= 60) ? 1 : o == 0 && nth < 40 ? 11 : 53;
        CHECK(nth > 50);
    }
}

// The library's own calls on a cache with nothing in it, so that each read of the index is one of
// the card: a new name's too, which the file layer looks up first.
TEST(a_name_added_with_a_failed_read) {
    start(0);
    unsigned failed = 0;
    for (uint64_t nth = 1; nth < 12; nth++) {
        memcpy(rd.image, whole, rd.bytes);
        CHECK_EQ(ext4_device_register(&rd.bd, "x"), EOK);
        CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
        uint32_t ino;
        struct ext4_inode inode;
        CHECK_EQ(ext4_raw_inode_fill("/x/d", &ino, &inode), EOK);
        CHECK_EQ(ext4_umount("/x/"), EOK);
        CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
        struct ext4_fs *fs = ext4_mount_fs("/x/");
        struct ext4_inode_ref dir;
        struct ext4_inode_ref child;
        CHECK_EQ(ext4_fs_get_inode_ref(fs, ino, &dir), EOK);
        CHECK_EQ(ext4_fs_get_inode_ref(fs, ino, &child), EOK);
        reads = 0;
        fail_read = nth;
        const int r = ext4_dir_add_entry(&dir, "new", 3, &child);
        const bool reached = reads >= nth;
        fail_read = 0;
        CHECK_EQ(r, reached ? EIO : EOK);
        failed += reached;
        CHECK(ext4_inode_has_flag(dir.inode, EXT4_INODE_FLAG_INDEX));
        ext4_fs_put_inode_ref(&child);
        ext4_fs_put_inode_ref(&dir);
        CHECK_EQ(ext4_umount("/x/"), EOK);
        CHECK_EQ(ext4_device_unregister("x"), EOK);
    }
    CHECK(failed >= 3 && failed < 11);          // the root, a node, a leaf
}

// A small directory whose index names a node past its end, or one in a hole: damage, and the names
// are found without the index.
TEST(an_index_that_names_a_block_that_is_not_there) {
    static const uint32_t blocks[] = { 4, 5, 1000, 0x0FFFFFFF, 3 };     // the last: in a hole
    for (unsigned b = 0; b < 5; b++) {
        memset(rd.image, 0, rd.bytes);
        fs_why_t why = { 0 };
        attach();
        CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
        mount_it();
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
        for (unsigned i = 0; i < 6; i++)
            CHECK_EQ(create(i), FS_OK);
        fs_stat_t st;
        if (blocks[b] == 3) {                   // blocks 0 to 2 are there: the size says four
            struct ext4_inode_ref ref;
            CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
            CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
            CHECK_EQ(ext4_inode_get_size(&ref.fs->sb, ref.inode), 3072u);
            ext4_inode_set_size(ref.inode, 4096);
            ref.dirty = true;
            CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        }
        fs_unmount();
        unsigned changed = 0;
        for (uint8_t *p = rd.image; p < rd.image + rd.bytes; p += 1024)
            if (p[6] == 1 && p[8] == '.' && p[29] == 8 && p[32] == 124 && p[34] > 1) {
                p[30] = 1;                      // a level of nodes
                for (unsigned i = 0; i < p[34]; i++)
                    memcpy(p + 32 + 8 * i + 4, &blocks[b], 4);
                changed++;
            }
        CHECK(changed > 0);
        mount_it();
        for (unsigned i = 0; i < 6; i++)
            CHECK_EQ(fs_stat(&FS_USER, path_of(i), &st), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, path_of(6), &st), FS_NOENT);
        CHECK_EQ(create(7), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, path_of(7), &st), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_unmount();
    }
}

// The same in a directory too large to be read without its index: the names below the damaged entry
// fail, the others are found, and the index stays.
TEST(a_large_index_that_names_a_block_that_is_not_there) {
    start(0);
    for (int hole = 0; hole < 2; hole++) {
        memcpy(rd.image, whole, rd.bytes);
        mount_it();
        fs_stat_t st;
        struct ext4_inode_ref ref;
        CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
        CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
        const uint64_t size = ext4_inode_get_size(&ref.fs->sb, ref.inode);
        const uint32_t past = (uint32_t)(size / 1024);
        if (hole)
            ext4_inode_set_size(ref.inode, size + 1024);
        ref.dirty = true;
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        fs_unmount();
        for (uint8_t *p = rd.image; p < rd.image + rd.bytes; p += 1024)
            if (p[6] == 1 && p[8] == '.' && p[29] == 8 && p[32] == 124 && p[30] == 1)
                memcpy(p + 32 + 8 + 4, &past, 4);       // the second of the root's entries
        mount_it();
        unsigned found = 0, failed = 0;
        for (unsigned i = 0; i < NAMES; i++) {
            const fs_err_t e = fs_stat(&FS_USER, path_of(i), &st);
            found += e == FS_OK;
            failed += e == FS_CORRUPT;
        }
        CHECK(found > 0 && failed > 0);
        CHECK_EQ(found + failed, NAMES);
        CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
        CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
        CHECK(ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX));
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        fs_unmount();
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
    RUN(a_name_added_with_a_failed_read);
    RUN(an_index_that_names_a_block_that_is_not_there);
    RUN(a_large_index_that_names_a_block_that_is_not_there);
    free(whole);
)
