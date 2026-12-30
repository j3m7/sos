// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What one call does at most, and what it leaves when it stops part of the way:
//   - a look-up and a step of a listing read a bounded number of blocks, whatever the directory's
//     index says, and a listing gets over a long run of emptied blocks;
//   - a write that stops keeps the bytes it wrote, and a size that says so;
//   - an extent block without entries is an error like any other damage.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
#include <ext4_balloc.h>
#include <ext4_blockdev.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_hash.h>
#include <ext4_inode.h>
#include <ext4_super.h>
#include <ext4_trans.h>

#include "core/wdog.h"
#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

static ramdisk_t rd;
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

static unsigned fed;
void wdog_feed(void) { fed++; }

// The blocks the library asks for, its cache's too, and the most between two feeds.
static unsigned gets, most;
int __real_ext4_trans_block_get(struct ext4_blockdev *bdev, struct ext4_block *b, uint64_t lba);
int __wrap_ext4_trans_block_get(struct ext4_blockdev *bdev, struct ext4_block *b, uint64_t lba);
int __wrap_ext4_trans_block_get(struct ext4_blockdev *bdev, struct ext4_block *b, uint64_t lba) {
    static unsigned seen, count;
    if (seen != fed || !gets)
        count = 0;
    seen = fed;
    gets++;
    if (++count > most)
        most = count;
    return __real_ext4_trans_block_get(bdev, b, lba);
}
static void count_anew(void) { gets = most = 0; }

static int alloc_left = -1;             // allocations until the card is full; -1: never
int __real_ext4_balloc_alloc_block(struct ext4_inode_ref *r, ext4_fsblk_t goal, ext4_fsblk_t *p);
int __wrap_ext4_balloc_alloc_block(struct ext4_inode_ref *r, ext4_fsblk_t goal, ext4_fsblk_t *p);
int __wrap_ext4_balloc_alloc_block(struct ext4_inode_ref *r, ext4_fsblk_t goal, ext4_fsblk_t *p) {
    if (alloc_left == 0) {
        alloc_left = -1;
        return ENOSPC;
    }
    if (alloc_left > 0)
        alloc_left--;
    return __real_ext4_balloc_alloc_block(r, goal, p);
}

static void mount_it(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);
}
static void start(const ext4_format_params_t *params) {
    CHECK(ramdisk_open(&rd, 16u << 20));
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_it();
}

static const char *path_of(unsigned i) {
    static char path[3 + 240 + 1];
    memcpy(path, "/d/", 3);
    memset(path + 3, 'x', 240);
    char digits[8];
    snprintf(digits, sizeof(digits), "%05u", i % 100000);
    memcpy(path + 3, digits, 5);
    path[243] = 0;
    return path;
}
static fs_err_t create(unsigned i) {
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, path_of(i), FS_O_WRITE | FS_O_CREATE);
    return e == FS_OK ? fs_close(&f) : e;
}
static unsigned listed(fs_err_t *err, char last[256]) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    *err = fs_opendir(&d, &FS_USER, "/d");
    if (*err != FS_OK)
        return 0;
    while ((*err = fs_readdir(&d, &st)) == FS_OK && st.name[0]) {
        n++;
        if (last)
            memcpy(last, st.name, sizeof(st.name));
    }
    fs_closedir(&d);
    return n;
}

// The directory's inode, and its block `n` in the image, for a change by hand.
static uint8_t *block_of(const char *path, uint32_t n, uint64_t new_size) {
    CHECK_EQ(ext4_device_register(&rd.bd, "x"), EOK);
    CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
    uint32_t ino;
    struct ext4_inode inode;
    struct ext4_inode_ref ref;
    char full[64];
    snprintf(full, sizeof(full), "/x%s", path);
    CHECK_EQ(ext4_raw_inode_fill(full, &ino, &inode), EOK);
    struct ext4_fs *fs = ext4_mount_fs("/x/");
    CHECK_EQ(ext4_fs_get_inode_ref(fs, ino, &ref), EOK);
    ext4_fsblk_t at = 0;
    CHECK_EQ(ext4_fs_get_inode_dblk_idx(&ref, n, &at, false), EOK);
    const uint32_t bs = ext4_sb_get_block_size(&fs->sb);
    if (new_size) {
        ext4_inode_set_size(ref.inode, new_size);
        ref.dirty = true;
    }
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_umount("/x/"), EOK);
    CHECK_EQ(ext4_device_unregister("x"), EOK);
    return rd.image + at * bs;
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}

#define NAMES 1500u                     // 3 or 4 in a block of 1 KB: more than 400 blocks

TEST(a_listing_gets_over_emptied_blocks) {
    start(&ext4_format_small);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    for (unsigned i = 0; i < NAMES; i++)
        CHECK_EQ(create(i), FS_OK);
    char last[256] = "", got[256] = "";
    fs_err_t e;
    CHECK_EQ(listed(&e, last), NAMES);
    CHECK_EQ(e, FS_OK);
    // All but the one that comes last, then that one too.
    for (unsigned i = 0; i < NAMES; i++)
        if (strcmp(path_of(i) + 3, last) != 0)
            CHECK_EQ(fs_remove(&FS_USER, path_of(i)), FS_OK);
    fed = 0;
    count_anew();
    CHECK_EQ(listed(&e, got), 1);
    CHECK_EQ(e, FS_OK);
    CHECK(strcmp(got, last) == 0);
    CHECK(fed > 0);
    CHECK(most < 800);
    CHECK_EQ(create(NAMES), FS_OK);
    CHECK_EQ(listed(&e, NULL), 2);
    CHECK_EQ(fs_remove(&FS_USER, path_of(NAMES)), FS_OK);
    char path[260];
    snprintf(path, sizeof(path), "/d/%s", last);
    CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
    CHECK_EQ(listed(&e, NULL), 0);
    CHECK_EQ(e, FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    fs_unmount();
    ramdisk_close(&rd);
}

static uint32_t get16(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}
static uint32_t hash_of(const char *name) {
    uint32_t hash = 0, minor, seed[4];
    const uint8_t *sb = rd.image + 1024;
    memcpy(seed, sb + 0xEC, sizeof(seed));
    CHECK_EQ(ext2_htree_hash(name, (int)strlen(name), seed,
                             sb[0xFC] + (get32(sb + 0x160) & 2 ? 3 : 0), &hash, &minor), EOK);
    return hash;
}
// Where /d's blocks are, and its leaves in the order of its index.
static uint32_t phys[4096], nblocks, leaf_no[4096], leaf_hash[4096], nleaves;
static uint8_t *at_block(uint32_t n) {
    return rd.image + (size_t)phys[n] * 1024;
}
static void map_directory(void) {
    CHECK_EQ(ext4_device_register(&rd.bd, "x"), EOK);
    CHECK_EQ(ext4_mount("x", "/x/", false), EOK);
    uint32_t ino;
    struct ext4_inode inode;
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_raw_inode_fill("/x/d", &ino, &inode), EOK);
    struct ext4_fs *fs = ext4_mount_fs("/x/");
    CHECK_EQ(ext4_fs_get_inode_ref(fs, ino, &ref), EOK);
    nblocks = (uint32_t)(ext4_inode_get_size(&fs->sb, ref.inode) / 1024);
    CHECK(nblocks <= 4096);
    for (uint32_t i = 0; i < nblocks; i++) {
        ext4_fsblk_t at = 0;
        CHECK_EQ(ext4_fs_get_inode_dblk_idx(&ref, i, &at, false), EOK);
        phys[i] = (uint32_t)at;
    }
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_umount("/x/"), EOK);
    CHECK_EQ(ext4_device_unregister("x"), EOK);
    const uint8_t *root = at_block(0) + 32;
    nleaves = 0;
    for (uint32_t i = 0; i < get16(root + 2); i++) {
        const uint32_t to = get32(root + 8 * i + 4), hash = i ? get32(root + 8 * i) : 0;
        const uint8_t *node = at_block(to) + 8;
        if (!at_block(0)[30]) {
            leaf_hash[nleaves] = hash;
            leaf_no[nleaves++] = to;
            continue;
        }
        for (uint32_t k = 0; k < get16(node + 2); k++) {
            leaf_hash[nleaves] = k ? get32(node + 8 * k) : hash;
            leaf_no[nleaves++] = get32(node + 8 * k + 4);
        }
    }
}
static void no_names(uint8_t *block) {
    memset(block, 0, 1024);
    block[5] = 4;                               // one record, 1024 bytes, unused
}
static unsigned names_in(const uint8_t *block) {
    unsigned n = 0;
    for (uint32_t at = 0; at < 1024; at += get16(block + at + 4))
        n += get32(block + at) != 0;
    return n;
}

// The names of one leaf are all there are: they are listed, wherever a call goes on after the
// emptied leaves before it, the one with the leaf's first hash too; and the directory isn't empty.
TEST(one_block_with_names_among_emptied_ones) {
    start(&ext4_format_small);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    for (unsigned i = 0; i < 5000; i++)
        CHECK_EQ(create(i), FS_OK);
    fs_unmount();
    map_directory();
    CHECK(nblocks > 1200);                      // over 1 MB: removed in the background
    uint8_t *kept = malloc(rd.bytes);
    CHECK(kept);
    memcpy(kept, rd.image, rd.bytes);
    unsigned first_there = 0, tried = 0;
    for (unsigned by_number = 0; by_number < 2; by_number++)
        for (uint32_t k = 250; k < 520; k += k == 262 ? 244 : 1) {
            memcpy(rd.image, kept, rd.bytes);
            // The kth leaf in the index's order, or the directory's block k.
            uint32_t only = by_number ? k : leaf_no[k];
            uint32_t hash = 1;
            for (uint32_t i = 0; i < nleaves; i++) {
                if (leaf_no[i] == only)
                    hash = leaf_hash[i];
                else
                    no_names(at_block(leaf_no[i]));
            }
            if (hash == 1)
                continue;                       // a node
            const uint8_t *leaf = at_block(only);
            const unsigned want = names_in(leaf);
            for (uint32_t at = 0; at < 1024; at += get16(leaf + at + 4)) {
                char name[256];
                snprintf(name, sizeof(name), "%.*s", leaf[at + 6], (const char *)leaf + at + 8);
                first_there += hash_of(name) == (hash & ~1u);
            }
            tried++;
            mount_it();
            fs_err_t e;
            CHECK_EQ(listed(&e, NULL), want);
            CHECK_EQ(e, FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_NOTEMPTY);
            fs_unmount();
        }
    CHECK(tried > 40 && first_there > 20);
    free(kept);
    ramdisk_close(&rd);
}

// An index of one level, changed by hand: leaves out of order, and leaves that begin after all their
// names. A few of those are passed over; many are damage, said after few reads.
TEST(leaves_in_a_wrong_place) {
    for (int what = 0; what < 3; what++) {      // 0: order; 1: a few such leaves; 2: many
        start(&ext4_format_small);
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
        for (unsigned i = 0; i < 12; i++)
            CHECK_EQ(create(i), FS_OK);
        fs_unmount();
        map_directory();
        CHECK(nleaves > 2);
        uint8_t *root = at_block(0) + 32;
        uint32_t top = 0;
        for (unsigned i = 0; i < 12; i++)
            top = hash_of(path_of(i) + 3) > top ? hash_of(path_of(i) + 3) : top;
        const uint32_t n = what == 0 ? 30 : what == 1 ? 6 : 100;
        root[2] = (uint8_t)n;
        for (uint32_t i = 1; i < n; i++) {
            put32(root + 8 * i, what ? top + 2 * i : i == 20 ? 0x1000 : i << 16);
            put32(root + 8 * i + 4, leaf_no[i % 2]);
        }
        if (what == 0)
            for (int i = 0; i < 2; i++)
                no_names(at_block(leaf_no[i]));
        // The walk is no longer than the directory: as many blocks as its index names.
        (void)block_of("/d", 0, 200 * 1024);
        mount_it();
        fs_dir_t d;
        fs_stat_t st;
        CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
        fs_err_t e;
        unsigned got = 0;
        do {
            fed = 0;
            count_anew();
            e = fs_readdir(&d, &st);
        } while (e == FS_OK && st.name[0] && ++got < 100);
        CHECK_EQ(e, what == 1 ? FS_OK : FS_CORRUPT);
        CHECK(got < 100 && (what == 0) == (got == 0));
        CHECK(gets < (what == 2 ? 60 : 300));
        fs_closedir(&d);
        fs_unmount();
        ramdisk_close(&rd);
    }
}

// Every entry of the index's root names one node, and the entries of that two leaves in turn.
// `hashes`: 0 all the same, 1 rising in the node, 2 those that go on with one hash, a name's that is
// looked for; `empty`: the leaves hold no name.
TEST(an_index_that_names_blocks_again_and_again) {
    for (int hashes = 0; hashes < 3; hashes++)
        for (int empty = 0; empty < 2; empty++) {
            start(&ext4_format_small);
            CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
            for (unsigned i = 0; i < 500; i++)
                CHECK_EQ(create(i), FS_OK);
            fs_unmount();
            uint8_t *root = block_of("/d", 0, 256u << 20);
            CHECK_EQ(root[30], 1);                              // two levels
            const uint32_t node_no = get32(root + 32 + 4);
            uint8_t *node = block_of("/d", node_no, 0);
            const uint32_t leaves[] = { get32(node + 8 + 4), get32(node + 16 + 4) };
            const uint32_t same = hash_of(path_of(20000) + 3) | 1;
            const unsigned root_n = get32(root + 32) & 0xFFFF;
            const unsigned node_n = get32(node + 8) & 0xFFFF;
            CHECK_EQ(root_n, 124);
            CHECK_EQ(node_n, 127);
            root[34] = (uint8_t)root_n;
            node[10] = (uint8_t)node_n;
            for (unsigned i = 1; i < root_n; i++) {
                put32(root + 32 + 8 * i, hashes == 1 ? i << 24 : hashes == 2 ? same : 0);
                put32(root + 32 + 8 * i + 4, node_no);
            }
            for (unsigned i = 1; i < node_n; i++) {
                put32(node + 8 + 8 * i, hashes == 1 ? i << 8 : hashes == 2 ? same : 0);
                put32(node + 8 + 8 * i + 4, leaves[i % 2]);
            }
            for (int i = 0; empty && i < 2; i++)
                no_names(block_of("/d", leaves[i], 0));
            mount_it();
            fs_stat_t st;
            fs_dir_t d;
            CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
            fs_err_t e = FS_OK;
            unsigned n = 0;
            do {
                fed = 0;
                count_anew();
                e = fs_readdir(&d, &st);
                CHECK(most < 2000);
                CHECK(gets < 129 * 2000);
            } while (e == FS_OK && st.name[0] && ++n < 1000);
            CHECK(n < 1000);
            fs_closedir(&d);
            // (After the listing: a look-up that finds damage gives the index up.)
            for (unsigned i = 0; i < 40; i++) {
                fed = 0;
                count_anew();
                CHECK(fs_stat(&FS_USER, path_of(20000 + i), &st) != FS_OK);
                CHECK(gets < 2000);
            }
            fs_unmount();
            ramdisk_close(&rd);
        }
}

// A large directory that has the blocks of one file, of 500 blocks without a name, 79 times over.
TEST(a_directory_that_has_blocks_many_times) {
    start(&ext4_format_small);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    static uint8_t empty[1024] = { [5] = 4 };   // one record of 1024 bytes, unused
    fs_file_t f, big;
    size_t n;
    CHECK_EQ(fs_open(&big, &FS_USER, "/big", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (int i = 0; i < 500; i++)
        CHECK_EQ(fs_write(&big, empty, sizeof(empty), &n), FS_OK);
    CHECK_EQ(fs_close(&big), FS_OK);
    // Another file's blocks in between, so that the directory has an extent block; then no name.
    CHECK_EQ(fs_open(&f, &FS_USER, "/other", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (unsigned i = 0; i < 150; i++) {
        CHECK_EQ(create(i), FS_OK);
        CHECK_EQ(fs_write(&f, empty, sizeof(empty), &n), FS_OK);
    }
    CHECK_EQ(fs_close(&f), FS_OK);
    for (unsigned i = 0; i < 150; i++)
        CHECK_EQ(fs_remove(&FS_USER, path_of(i)), FS_OK);
    fs_unmount();
    const uint32_t at = (uint32_t)((block_of("/big", 0, 0) - rd.image) / 1024);
    CHECK_EQ((block_of("/big", 499, 0) - rd.image) / 1024, at + 499);
    const uint32_t root = (uint32_t)((block_of("/d", 0, (1 + 79 * 500) * 1024ull) - rd.image) / 1024);
    unsigned changed = 0;
    for (uint8_t *b = rd.image; b < rd.image + rd.bytes; b += 1024)
        if (b[0] == 0x0A && b[1] == 0xF3 && b[6] == 0 && b[2] > 10 && get32(b + 12) == 0 &&
            get32(b + 12 + 8) == root) {
            b[2] = 80;
            put32(b + 12 + 4, 1);
            for (uint32_t i = 1; i < 80; i++) {
                put32(b + 12 + 12 * i, 1 + (i - 1) * 500);
                put32(b + 12 + 12 * i + 4, 500);
                put32(b + 12 + 12 * i + 8, at);
            }
            changed++;
        }
    CHECK(changed > 0);
    mount_it();
    fed = 0;
    count_anew();
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_CORRUPT);
    CHECK(most < 1000);
    CHECK(gets < 129 * 1000);
    CHECK(fed > 0);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    ramdisk_close(&rd);
}

// What ".." says in a directory doesn't matter to its removal.
TEST(a_directory_is_removed_from_where_it_is) {
    for (int is_dir = 0; is_dir < 2; is_dir++) {
        start(&ext4_format_default);
        CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_USER, "/a/x"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/b"), FS_OK);
        fs_file_t f;
        if (is_dir)
            CHECK_EQ(fs_mkdir(&FS_ROOT, "/b/x"), FS_OK);
        CHECK_EQ(fs_open(&f, &FS_ROOT, is_dir ? "/b/x/f" : "/b/x", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        fs_stat_t st, b;
        CHECK_EQ(fs_stat(&FS_ROOT, "/b", &b), FS_OK);
        fs_unmount();
        uint8_t *x = block_of("/a/x", 0, 0);
        CHECK(memcmp(x + 12 + 8, "..", 2) == 0);
        put32(x + 12, b.id.ino);
        mount_it();
        CHECK_EQ(fs_remove(&FS_USER, "/a/x"), FS_OK);
        CHECK_EQ(fs_stat(&FS_ROOT, "/a/x", &st), FS_NOENT);
        CHECK_EQ(fs_stat(&FS_ROOT, is_dir ? "/b/x/f" : "/b/x", &st), FS_OK);
        fs_unmount();
        static char out[4096];
        if (ramdisk_have_e2fsck())
            CHECK_EQ(ramdisk_e2fsck(&rd, out, sizeof(out)), 0);
        ramdisk_close(&rd);
    }
}

TEST(a_write_that_stops_keeps_what_it_wrote) {
    static uint8_t buf[32 << 10], back[32 << 10];
    for (int what = 1; what < 4; what++) {      // 1: no block after the third; 2: the data; 3: both
        start(&ext4_format_default);
        size_t n = 0;
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_USER, "/new", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_open(&f, &FS_ROOT, "/old", FS_O_WRITE | FS_O_CREATE), FS_OK);
        memset(buf, 'o', sizeof(buf));
        CHECK_EQ(fs_write(&f, buf, sizeof(buf), &n), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_remove(&FS_ROOT, "/old"), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);

        CHECK_EQ(fs_open(&f, &FS_USER, "/new", FS_O_WRITE), FS_OK);
        memset(buf, 'n', sizeof(buf));
        if (what & 1)
            alloc_left = 3;
        if (what & 2)
            rd.fail_write_from = rd.writes + 1, rd.fail_write_count = 1;
        CHECK(fs_write(&f, buf, sizeof(buf), &n) != FS_OK);
        rd.fail_write_from = rd.fail_write_count = 0;
        alloc_left = -1;
        fs_close(&f);
        fs_unmount();
        mount_it();
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, "/new", &st), FS_OK);
        CHECK_EQ(fs_open(&f, &FS_USER, "/new", FS_O_READ), FS_OK);
        n = 0;
        CHECK_EQ(fs_read(&f, back, sizeof(back), &n), FS_OK);
        CHECK_EQ(n, st.size);
        CHECK(n == 0 || memcmp(back, buf, n) == 0);
        if (what == 1)
            CHECK_EQ(n, 3 * 4096);              // the blocks it got
        CHECK_EQ(fs_close(&f), FS_OK);
        fs_unmount();
        static char out[4096];
        if (ramdisk_have_e2fsck())
            CHECK_EQ(ramdisk_e2fsck(&rd, out, sizeof(out)), 0);
        ramdisk_close(&rd);
    }
}

TEST(an_extent_block_without_entries) {
    static uint8_t buf[1024];
    for (int op = 0; op < 3; op++) {
        start(&ext4_format_small);
        fs_file_t f, g;
        size_t n;
        // Two files in turn, a block each: more extents than one block of them holds.
        CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_open(&g, &FS_USER, "/b", FS_O_WRITE | FS_O_CREATE), FS_OK);
        for (int i = 0; i < 200; i++) {
            CHECK_EQ(fs_write(&f, buf, sizeof(buf), &n), FS_OK);
            CHECK_EQ(fs_write(&g, buf, sizeof(buf), &n), FS_OK);
        }
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_close(&g), FS_OK);
        fs_unmount();
        // The second leaf of each file's tree: magic, 0 depth, the first block not 0.
        unsigned changed = 0;
        for (uint8_t *b = rd.image; b < rd.image + rd.bytes; b += 1024)
            if (b[0] == 0x0A && b[1] == 0xF3 && b[6] == 0 && b[2] && get32(b + 12)) {
                b[2] = b[3] = 0;
                changed++;
            }
        CHECK(changed >= 2);
        mount_it();
        fs_err_t e = FS_OK;
        if (op == 0) {
            e = fs_remove(&FS_USER, "/a");      // it may only be moved out of the way in the call
        } else if (op == 1) {
            e = fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
            if (e == FS_OK)
                fs_close(&f);
        } else {
            CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_seek(&f, 150 * 1024), FS_OK);
            e = fs_truncate(&f);
            fs_close(&f);
        }
        bool more = true;
        for (int i = 0; more && i < 10 && e == FS_OK; i++)
            e = fs_background(&more);
        // The cut finds nothing mapped behind it, by the last of those blocks, and succeeds.
        CHECK_EQ(e, op == 2 ? FS_OK : FS_CORRUPT);
        fs_unmount();
        ramdisk_close(&rd);
    }
}

TEST_MAIN(
    RUN(a_listing_gets_over_emptied_blocks);
    RUN(one_block_with_names_among_emptied_ones);
    RUN(leaves_in_a_wrong_place);
    RUN(an_index_that_names_blocks_again_and_again);
    RUN(a_directory_that_has_blocks_many_times);
    RUN(a_directory_is_removed_from_where_it_is);
    RUN(a_write_that_stops_keeps_what_it_wrote);
    RUN(an_extent_block_without_entries);
)
