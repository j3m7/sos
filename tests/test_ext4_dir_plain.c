// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory without an index, as Linux makes a new one: one block with "." and "..". It gets an
// index when its block is full, whatever call brings the name that doesn't fit; an allocation that
// fails or a power cut on the way leaves the names there were. One that has as many blocks as are
// searched, and no index, takes no more names: "no space", before anything has changed.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
#include <ext4_block_group.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_super.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define BYTES (16u << 20)

static ramdisk_t rd;
static uint8_t *kept;
static const ext4_format_params_t *params;
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

static bool mount_it(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED)
        return false;
    fs_set_card_owners(FS_OWNERS_OURS);
    return true;
}
static void sound(void) {
    static char out[4096];
    int bad = params == &ext4_format_default ? ramdisk_check(&rd, false, out, sizeof(out)) : 0;
    if (!bad && ramdisk_have_e2fsck())
        bad = ramdisk_e2fsck(&rd, out, sizeof(out));
    if (bad)
        printf("check: %d\n%.600s\n", bad, out);
    CHECK_EQ(bad, 0);
}

static const char *name_of(const char *dir, unsigned i, unsigned n) {
    static char path[2][300];
    static unsigned turn;
    char *p = path[turn++ % 2];
    int at = snprintf(p, 300, "%s/%04u", dir, i);
    const unsigned end = (unsigned)strlen(dir) + 1 + n;
    while ((unsigned)at < end)
        p[at++] = 'x';
    p[at] = 0;
    return p;
}
static fs_err_t create(const char *path) {
    fs_file_t f;
    fs_err_t e = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE);
    return e == FS_OK ? fs_close(&f) : e;
}
// Emptied and written: a large file is put in its place.
static fs_err_t write_over(const char *path) {
    fs_file_t f;
    size_t n;
    fs_err_t e = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (e == FS_OK)
        e = fs_write(&f, "new", 3, &n);
    return e == FS_OK ? fs_close(&f) : e;
}
static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_USER, path, &st) == FS_OK;
}
static unsigned listed(const char *path) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, path), FS_OK);
    fs_err_t e;
    while ((e = fs_readdir(&d, &st)) == FS_OK && st.name[0])
        n++;
    CHECK_EQ(e, FS_OK);
    fs_closedir(&d);
    return n;
}
static bool has_index(uint32_t *blocks) {
    fs_stat_t st;
    struct ext4_inode_ref ref;
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    bool on = ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX);
    *blocks = (uint32_t)(ext4_inode_get_size(&ref.fs->sb, ref.inode) / params->block_size);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    return on;
}

#define LEN 100u                                // of a name: 108 bytes in a block
// /d without an index with `names` names, made while the volume has none; /o with a file and a
// directory; mounted, the volume's indexes on.
static void start(const ext4_format_params_t *p, unsigned names) {
    params = p;
    memset(rd.image, 0, rd.bytes);
    fs_ext4_device_t d = { .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    CHECK(mount_it());
    CHECK_EQ(fs_mkdir(&FS_USER, "/o"), FS_OK);
    CHECK_EQ(create("/o/file"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/o/dir"), FS_OK);
    struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
    const uint32_t features = sb->features_compatible;
    sb->features_compatible = features & ~(uint32_t)EXT4_FCOM_DIR_INDEX;
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    for (unsigned i = 0; i < names; i++)
        CHECK_EQ(create(name_of("/d", i, LEN)), FS_OK);
    sb->features_compatible = features;
}
static unsigned in_one_block(void) {
    return (params->block_size - 24) / (8 + LEN);
}

typedef enum { CREATE, MKDIR, RENAME, MOVE_FILE, MOVE_DIR, WAYS } way_t;
static fs_err_t bring(way_t way, const char *to) {
    switch (way) {
    case CREATE: return create(to);
    case MKDIR: return fs_mkdir(&FS_USER, to);
    case RENAME: return fs_rename(&FS_USER, name_of("/d", 0, LEN), to, 0);
    case MOVE_FILE: return fs_rename(&FS_USER, "/o/file", to, 0);
    default: return fs_rename(&FS_USER, "/o/dir", to, 0);
    }
}
static const ext4_format_params_t *const sizes[] = { &ext4_format_default, &ext4_format_small };

TEST(a_full_block_gets_an_index) {
    for (unsigned s = 0; s < 2; s++)
        for (way_t way = 0; way < WAYS; way++)
            for (unsigned removed = 0; removed < 2; removed++) {
                params = sizes[s];
                const unsigned full = in_one_block();
                start(sizes[s], full);
                uint32_t blocks;
                CHECK(!has_index(&blocks));
                CHECK_EQ(blocks, 1);
                // With names gone the room is between the others, too little for a long one.
                if (removed)
                    CHECK_EQ(fs_remove(&FS_USER, name_of("/d", 3, LEN)), FS_OK);
                const char *to = name_of("/d", 9000, 240);
                char kept_name[300];
                snprintf(kept_name, sizeof(kept_name), "%s", to);
                CHECK_EQ(bring(way, kept_name), FS_OK);
                CHECK(has_index(&blocks));
                CHECK(blocks == 2 || blocks == 3);
                CHECK(there(kept_name));
                unsigned found = 0;
                for (unsigned i = 0; i < full; i++)
                    found += there(name_of("/d", i, LEN));
                CHECK_EQ(found, full - removed - (way == RENAME));
                CHECK_EQ(listed("/d"), found + 1);
                CHECK(there("/d/.."));
                fs_unmount();
                sound();
                CHECK(mount_it());
                for (unsigned i = 0; i < 300; i++)
                    CHECK_EQ(create(name_of("/d", 1000 + i, 40)), FS_OK);
                CHECK_EQ(listed("/d"), found + 301);
                fs_unmount();
                sound();
            }
}

// Every length of the name that doesn't fit, and a block whose last record is of any length.
TEST(any_length) {
    for (unsigned n = 5; n <= 255; n += 10) {
        start(&ext4_format_small, 0);
        unsigned i = 0;
        uint32_t blocks = 1;
        for (; !has_index(&blocks) && i < 200; i++)
            CHECK_EQ(create(name_of("/d", i, n)), FS_OK);
        CHECK(i < 200);
        unsigned found = 0;
        for (unsigned k = 0; k < i; k++)
            found += there(name_of("/d", k, n));
        CHECK_EQ(found, i);
        fs_unmount();
        sound();
    }
}

#define SEARCHED 64u
TEST(no_space_where_all_that_is_searched_is_full) {
    for (unsigned s = 0; s < 2; s++) {
        params = sizes[s];
        // A block after the first has no dots.
        const unsigned more = params->block_size / (8 + LEN);
        const unsigned full = in_one_block() + (SEARCHED - 1) * more;
        start(sizes[s], full);
        uint32_t blocks;
        CHECK(!has_index(&blocks));
        CHECK_EQ(blocks, SEARCHED);
        for (way_t way = 0; way < WAYS; way++) {
            char to[300];
            snprintf(to, sizeof(to), "%s", name_of("/d", 9000, 240));
            CHECK_EQ(bring(way, to), FS_NOSPC);
            CHECK(!fs_ext4_read_only());
            CHECK(!there(to));
        }
        // In the place of a name that is there: no more room is needed.
        for (unsigned i = 0; i < full; i += full / 7) {
            CHECK_EQ(create("/o/new"), FS_OK);
            CHECK_EQ(fs_rename(&FS_USER, "/o/new", name_of("/d", i, LEN), FS_RENAME_REPLACE),
                     FS_OK);
            CHECK(there(name_of("/d", i, LEN)) && !there("/o/new"));
            CHECK_EQ(write_over(name_of("/d", i, LEN)), FS_OK);
        }
        CHECK_EQ(listed("/d"), full);
        CHECK(!fs_ext4_read_only());
        CHECK(there("/o/file") && there("/o/dir") && there(name_of("/d", 0, LEN)));
        CHECK(!has_index(&blocks));
        CHECK_EQ(blocks, SEARCHED);
        // Room again, in the last block too.
        CHECK_EQ(fs_remove(&FS_USER, name_of("/d", full - 1, LEN)), FS_OK);
        CHECK_EQ(create(name_of("/d", 9001, LEN)), FS_OK);
        CHECK(!fs_ext4_read_only());
        fs_unmount();
        sound();
    }
}

// /d's block on the volume, which is let go; its bytes.
static uint8_t *block_of_d(uint32_t *block) {
    fs_stat_t st;
    struct ext4_inode_ref ref;
    ext4_fsblk_t at = 0;
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    CHECK_EQ(ext4_fs_get_inode_dblk_idx(&ref, 0, &at, false), EOK);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    fs_unmount();
    *block = (uint32_t)at;
    return rd.image + at * params->block_size;
}

// Blocks that no index is made of: each is as before the call, or has the new name beside it.
TEST(a_block_that_gets_no_index) {
    enum { NO_NAME, NO_DOT, DOTS_TURNED, BAD_LENGTH, NO_FEATURE, ODD_SIZE, KINDS };
    for (unsigned s = 0; s < 2; s++)
        for (unsigned kind = 0; kind < KINDS; kind++) {
            params = sizes[s];
            const unsigned full = in_one_block();
            start(sizes[s], full);
            uint32_t at, blocks;
            uint8_t *b = block_of_d(&at);
            const uint32_t third = 24;
            if (kind == NO_NAME)
                b[third + 6] = 0;
            else if (kind == NO_DOT)
                b[8] = '-';
            else if (kind == DOTS_TURNED) {
                b[6] = 2, b[9] = '.', b[12 + 6] = 1;
            } else if (kind == BAD_LENGTH)
                b[third + 4] = 6;
            uint8_t *copy = malloc(params->block_size);
            memcpy(copy, b, params->block_size);
            CHECK(mount_it());
            struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
            if (kind == NO_FEATURE)
                sb->features_compatible &= ~(uint32_t)EXT4_FCOM_DIR_INDEX;
            if (kind == ODD_SIZE) {
                fs_stat_t st;
                struct ext4_inode_ref ref;
                CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
                CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
                ext4_inode_set_size(ref.inode, params->block_size + 100);
                CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
            }
            fs_err_t e = create(name_of("/d", 9000, 240));
            const bool refused = kind == BAD_LENGTH || kind == ODD_SIZE;
            CHECK_EQ(e, refused ? FS_CORRUPT : FS_OK);
            CHECK_EQ(fs_ext4_read_only() != FS_EXT4_WRITABLE, refused);
            CHECK(!has_index(&blocks));
            fs_unmount();
            CHECK(memcmp(copy, b, params->block_size) == 0);
            free(copy);
        }
}

// The volume says that the directory's own block is free, and nothing else is: the call ends.
TEST(its_own_block_is_not_a_new_one) {
    for (unsigned s = 0; s < 2; s++) {
        params = sizes[s];
        start(sizes[s], in_one_block());
        struct ext4_fs *fs = ext4_mount_fs("/");
        const uint32_t groups = ext4_block_group_cnt(&fs->sb);
        uint32_t bitmaps[64];
        CHECK(groups <= 64);
        for (uint32_t g = 0; g < groups; g++) {
            struct ext4_block_group_ref bg;
            CHECK_EQ(ext4_fs_get_block_group_ref(fs, g, &bg), EOK);
            bitmaps[g] = (uint32_t)ext4_bg_get_block_bitmap(bg.block_group, &fs->sb);
            CHECK_EQ(ext4_fs_put_block_group_ref(&bg), EOK);
        }
        uint32_t at;
        const uint32_t first = ext4_get32(&fs->sb, first_data_block);
        const uint32_t per = ext4_get32(&fs->sb, blocks_per_group);
        block_of_d(&at);
        for (uint32_t g = 0; g < groups; g++)
            memset(rd.image + (size_t)bitmaps[g] * params->block_size, 0xff, params->block_size);
        const uint32_t bit = (at - first) % per;
        rd.image[(size_t)bitmaps[(at - first) / per] * params->block_size + bit / 8] &=
            (uint8_t)~(1u << bit % 8);
        CHECK(mount_it());
        CHECK_EQ(create(name_of("/d", 9000, 240)), FS_CORRUPT);
        CHECK(there(name_of("/d", 1, LEN)));
        fs_unmount();
    }
}

// Before or after, and nothing between: the names there were, and the new one or not.
static void whole(way_t way, const char *to, bool must, bool mustnt) {
    CHECK(mount_it());
    const bool came = there(to);
    CHECK(!must || came);
    CHECK(!mustnt || !came);
    const unsigned full = in_one_block();
    unsigned found = 0;
    for (unsigned i = 1; i < full; i++)
        found += there(name_of("/d", i, LEN));
    CHECK_EQ(found, full - 1);
    CHECK_EQ(there(name_of("/d", 0, LEN)), way != RENAME || !came);
    CHECK_EQ(there("/o/file"), way != MOVE_FILE || !came);
    CHECK_EQ(there("/o/dir"), way != MOVE_DIR || !came);
    CHECK_EQ(listed("/d"), full + (came && way != RENAME));
    uint32_t blocks;
    CHECK_EQ(has_index(&blocks), came);
    CHECK_EQ(create("/d/after"), FS_OK);
    fs_unmount();
    sound();
}

TEST(an_allocation_fails) {
    unsigned met = 0;
    for (unsigned s = 0; s < 2; s++)
        for (way_t way = 0; way < WAYS; way++) {
            params = sizes[s];
            start(sizes[s], in_one_block());
            fs_unmount();
            memcpy(kept, rd.image, rd.bytes);
            char to[300];
            snprintf(to, sizeof(to), "%s", name_of("/d", 9000, 240));
            for (uint64_t n = 1; ; n++) {
                memcpy(rd.image, kept, rd.bytes);
                CHECK(mount_it());
                ramdisk_allocs = 0;
                ramdisk_alloc_fail_at = n;
                const fs_err_t e = bring(way, to);
                const bool reached = ramdisk_allocs >= n;
                ramdisk_alloc_fail_at = 0;
                fs_unmount();
                if (!reached) {
                    CHECK_EQ(e, FS_OK);
                    break;
                }
                met++;
                CHECK(e == FS_OK || e == FS_NOMEM);
                whole(way, to, e == FS_OK, false);
            }
        }
    CHECK(met > 50);
}

typedef struct { uint64_t sector; uint32_t count; uint8_t *data; } write_t;
static write_t writes[4096];
static unsigned nwrites;
static void record(void *ctx, uint64_t sector, uint32_t count, const void *buf) {
    (void)ctx;
    CHECK(nwrites < 4096);
    write_t *w = &writes[nwrites++];
    *w = (write_t){ sector, count, malloc(count * 512u) };
    memcpy(w->data, buf, count * 512u);
}
TEST(the_power_goes) {
    static uint8_t *mounted;
    mounted = malloc(BYTES);
    CHECK(mounted);
    for (unsigned s = 0; s < 2; s++)
        for (way_t way = 0; way < WAYS; way++) {
            params = sizes[s];
            start(sizes[s], in_one_block());
            CHECK_EQ(fs_sync_all(), FS_OK);
            memcpy(mounted, rd.image, rd.bytes);
            char to[300];
            snprintf(to, sizeof(to), "%s", name_of("/d", 9000, 240));
            nwrites = 0;
            rd.on_write = record;
            CHECK_EQ(bring(way, to), FS_OK);
            CHECK_EQ(fs_sync_all(), FS_OK);
            const unsigned done = nwrites;      // all of it is on the card from here
            fs_unmount();
            rd.on_write = NULL;
            CHECK(done > 5);
            for (unsigned cut = 0; cut <= nwrites; cut++) {
                memcpy(rd.image, mounted, rd.bytes);
                for (unsigned i = 0; i < cut; i++)
                    memcpy(rd.image + writes[i].sector * 512, writes[i].data,
                           writes[i].count * 512u);
                whole(way, to, cut >= done, cut == 0);
            }
            for (unsigned i = 0; i < nwrites; i++)
                free(writes[i].data);
        }
    free(mounted);
}

TEST_MAIN(
    static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB,
                                               FS_EXT4_GROUP_MS, FS_EXT4_GROUP_BLOCKS };
    fs_ext4_group_set(&group_off);
    if (!ramdisk_open(&rd, BYTES) || !(kept = malloc(BYTES)))
        return 1;
    RUN(a_full_block_gets_an_index);
    RUN(any_length);
    RUN(no_space_where_all_that_is_searched_is_full);
    RUN(a_block_that_gets_no_index);
    RUN(its_own_block_is_not_a_new_one);
    RUN(an_allocation_fails);
    RUN(the_power_goes);
    free(kept);
)
