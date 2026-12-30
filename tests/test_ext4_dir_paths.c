// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The way through a directory's index (lib/lwext4/src/ext4_dir_idx.c): the root, a node below it
// at most, and a leaf are blocks of their own. An index written by hand in which one of them is
// another as well: a creation ends with an error and changes neither block, and lookups, listings
// and removals end. Where the way itself can't be found, the index is given up. And a volume
// whose bitmap has the root for a free block: a creation that would get it ends with an error.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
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
#define OK(x) CHECK_EQ(x, EOK)

static ramdisk_t rd;
static uint32_t bs;
static uint8_t *root, *leaf;            // the directory's two blocks, in the image
static uint32_t root_at, leaf_at, dir_ino;
static const ext4_format_params_t *params;
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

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
static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v) {
    put16(p, v & 0xFFFF);
    put16(p + 2, v >> 16);
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// A new volume with a new directory /d, unmounted; and where its two blocks are.
static void start(const ext4_format_params_t *p) {
    params = p;
    bs = p->block_size;
    memset(rd.image, 0, rd.bytes);
    attach();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_it();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    fs_unmount();

    uint32_t ino = 0;
    struct ext4_inode inode;
    struct ext4_inode_ref ref;
    ext4_fsblk_t r = 0, l = 0;
    OK(ext4_device_register(&rd.bd, "x"));
    OK(ext4_mount("x", "/x/", false));
    OK(ext4_raw_inode_fill("/x/d", &ino, &inode));
    OK(ext4_fs_get_inode_ref(ext4_mount_fs("/x/"), ino, &ref));
    OK(ext4_fs_get_inode_dblk_idx(&ref, 0, &r, false));
    OK(ext4_fs_get_inode_dblk_idx(&ref, 1, &l, false));
    OK(ext4_fs_put_inode_ref(&ref));
    OK(ext4_umount("/x/"));
    OK(ext4_device_unregister("x"));
    root = rd.image + r * bs;
    leaf = rd.image + l * bs;
    root_at = (uint32_t)r;
    leaf_at = (uint32_t)l;
    dir_ino = ino;
}

// Entries without room between them, from `at` to the block's end. `two`: each name's bytes 2, 3.
static void pack(uint8_t *b, unsigned at, unsigned two) {
    for (unsigned i = 0; at < bs; i++) {
        const unsigned len = bs - at >= 40 ? 20 : bs - at;
        put32(b + at, 11);
        put16(b + at + 4, len);
        b[at + 6] = (uint8_t)(len - 8);
        b[at + 7] = 1;
        memset(b + at + 8, 'q', len - 8);
        b[at + 8] = (uint8_t)('a' + i % 26);
        b[at + 9] = (uint8_t)('a' + i / 26);
        put16(b + at + 10, two);
        at += len;
    }
}
// `b` as an index node with one entry, for the directory's block `to`.
static void node(uint8_t *b, unsigned to) {
    put32(b, 0);
    put16(b + 4, 12);
    b[6] = b[7] = 0;
    put16(b + 8, (bs - 8) / 8);
    put16(b + 10, 1);
    put32(b + 12, to);
}

// What the file layer does with the directory: no creation works, and its blocks stay as they are.
static void use(void) {
    static uint8_t was_root[4096], was_leaf[4096];
    memcpy(was_root, root, bs);
    memcpy(was_leaf, leaf, bs);
    char name[260];
    for (unsigned n = 5; n <= 255; n += 50) {
        mount_it();
        memcpy(name, "/d/", 3);
        memset(name + 3, 'n', n);
        name[3 + n] = 0;
        fs_stat_t st;
        CHECK(fs_stat(&FS_USER, name, &st) != FS_OK);
        fs_dir_t d;
        if (fs_opendir(&d, &FS_USER, "/d") == FS_OK) {
            for (unsigned i = 0; i < 5000; i++)
                if (fs_readdir(&d, &st) != FS_OK || !st.name[0])
                    break;
            fs_closedir(&d);
        }
        fs_file_t f;
        CHECK(fs_open(&f, &FS_USER, name, FS_O_WRITE | FS_O_CREATE) != FS_OK);
        CHECK(fs_mkdir(&FS_USER, name) != FS_OK);
        (void)fs_remove(&FS_USER, name);
        fs_unmount();
        CHECK(!memcmp(was_root, root, bs));
        CHECK(!memcmp(was_leaf, leaf, bs));
    }
}

static const ext4_format_params_t *const sizes[] = { &ext4_format_default, &ext4_format_small };
static const unsigned twos[] = { 0, 1, 2, 126, 513, 0xFFFF };

TEST(a_node_is_not_its_own_leaf) {
    for (unsigned s = 0; s < 2; s++)
        for (unsigned k = 0; k < sizeof(twos) / sizeof(twos[0]); k++) {
            start(sizes[s]);
            root[30] = 1;                       // one level below the root: block 1
            node(leaf, 1);
            pack(leaf, 12, twos[k]);
            put32(leaf + 12, 1);
            use();
        }
}

TEST(the_root_is_not_a_leaf) {
    for (unsigned s = 0; s < 2; s++) {
        start(sizes[s]);
        put32(root + 36, 0);                    // the first entry: block 0
        use();
        start(sizes[s]);
        root[30] = 1;                           // the same, below a node
        node(leaf, 0);
        use();
    }
}

TEST(the_root_is_not_the_node_below_it) {
    for (unsigned s = 0; s < 2; s++) {
        start(sizes[s]);
        root[30] = 1;
        put32(root + 36, 0);
        put16(root + 8, (bs - 8) / 8);          // read as a node: its limit, and a count
        put16(root + 10, 1);
        // Found while the way is looked for: the index is given up, and the directory, which is small,
        // read block by block from then on.
        mount_it();
        fs_file_t f;
        fs_stat_t st;
        CHECK_EQ(fs_open(&f, &FS_USER, "/d/name", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        fs_unmount();
        mount_it();
        CHECK_EQ(fs_stat(&FS_USER, "/d/name", &st), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/d/name"), FS_OK);
        fs_unmount();
    }
}

// The directory with a block map of 12 blocks and no more room in it, and a volume whose bitmaps say
// that two blocks are free: one, and the directory's root. The next block of the directory needs an
// indirect block, and that is the root. `below`: a full node below the root, too.
static void the_root_is_free(bool below) {
    const uint32_t first = get32(rd.image + 1024 + 20), per_group = bs * 8;
    const uint32_t high = bs == 1024 ? 6000 : 3000;
    uint8_t *groups = rd.image + (size_t)(first + 1) * bs;
    uint8_t *bitmap = rd.image + (size_t)get32(groups) * bs;
    uint8_t *inode = rd.image + (size_t)get32(groups + 8) * bs + (size_t)(dir_ino - 1) * 256;

    CHECK(dir_ino <= get32(rd.image + 1024 + 40) && high + 500 < per_group);
    put32(inode + 32, get32(inode + 32) & ~0x80000u);       // no extents
    memset(inode + 40, 0, 60);
    put32(inode + 40, root_at);
    put32(inode + 44, leaf_at);
    for (uint32_t i = 2; i < 12; i++) {
        put32(inode + 40 + 4 * i, high + i);
        put16(rd.image + (size_t)(high + i) * bs + 4, bs);  // one empty entry
    }
    put32(inode + 4, 12 * bs);
    memset(leaf, 0, bs);
    if (below) {
        root[30] = 1;
        node(leaf, 2);
        put16(leaf + 10, (bs - 8) / 8);                     // every place taken
        for (uint32_t e = 1; e < (bs - 8) / 8; e++) {
            put32(leaf + 8 + 8 * e, 0xFFFFFF00u);
            put32(leaf + 12 + 8 * e, 3);
        }
        pack(rd.image + (size_t)(high + 2) * bs, 0, 0x7171);
    } else {
        pack(leaf, 0, 0x7171);
    }
    memset(bitmap, 0xFF, bs);
    if (rd.bytes / bs > per_group)
        memset(rd.image + (size_t)get32(groups + 32) * bs, 0xFF, bs);
    const uint32_t free_ones[] = { high + 500, root_at };
    for (unsigned i = 0; i < 2; i++)
        bitmap[(free_ones[i] - first) / 8] &= (uint8_t)~(1u << (free_ones[i] - first) % 8);
}

TEST(the_root_is_taken_for_a_new_block) {
    for (unsigned s = 0; s < 2; s++)
        for (int below = 0; below < 2; below++) {
            start(sizes[s]);
            the_root_is_free(below);
            static uint8_t was[4096];
            memcpy(was, root, bs);
            mount_it();
            static char name[204];
            memset(name, 'n', sizeof(name) - 1);
            memcpy(name, "/d/", 3);
            fs_file_t f;
            CHECK(fs_open(&f, &FS_USER, name, FS_O_WRITE | FS_O_CREATE) != FS_OK);
            fs_unmount();
            CHECK(!memcmp(was, root, bs));
        }
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    if (!ramdisk_open(&rd, BYTES))
        return 1;
    RUN(a_node_is_not_its_own_leaf);
    RUN(the_root_is_not_a_leaf);
    RUN(the_root_is_not_the_node_below_it);
    RUN(the_root_is_taken_for_a_new_block);
)
