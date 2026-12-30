// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the journal lies is worked out once, at the mount (jbd_keep_place(), ext4_journal.c): each
// block's place is the one its inode gives, whatever the journal's shape, and with a small cache no
// commit reads it from the card again.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_journal.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define BYTES (64u << 20)
#define B 4096u
#define JOURNAL 8u

static ramdisk_t rd;
static char out[4096];
static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

// Reads of one block of the card.
static uint64_t watched, seen;
static int (*real_bread)(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt);
static int bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    const uint64_t at = watched * (B / 512);
    seen += watched && blk < at + B / 512 && blk + cnt > at;
    return real_bread(bd, buf, blk, cnt);
}

static void attach(void) {
    static fs_ext4_device_t d;
    d = (fs_ext4_device_t){ .bd = &rd.bd, .params = &ext4_format_default, .bytes = rd.bytes,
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
static void format(void) {
    memset(rd.image, 0, rd.bytes);
    attach();
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
// The journal's inode, in group 0's table.
static uint8_t *inode(void) {
    return rd.image + (uint64_t)get32(rd.image + B + 8) * B + (JOURNAL - 1) * 256;
}

// Every block of the log is where the inode says; the runs kept.
static uint32_t places(void) {
    struct jbd_fs *j = ext4_mount_fs("/")->jbd_fs;
    CHECK(j != NULL);
    if (!j)
        return 0;
    const uint32_t blocks = __builtin_bswap32(j->sb.maxlen);
    CHECK_EQ(blocks, 1024u);
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < blocks; i++) {
        ext4_fsblk_t kept = 0, there = 1;
        CHECK_EQ(jbd_inode_bmap(j, i, &kept), EOK);
        CHECK_EQ(ext4_fs_get_inode_dblk_idx(&j->inode_ref, i, &there, false), EOK);
        wrong += kept != there;
    }
    CHECK_EQ(wrong, 0u);
    ext4_fsblk_t past;
    CHECK(jbd_inode_bmap(j, blocks, &past) != EOK);
    return j->run_count;
}

static void work(void) {
    char path[] = "/00";
    for (unsigned i = 0; i < 40; i++) {
        fs_file_t f;
        size_t n;
        path[1] = (char)('a' + i / 10), path[2] = (char)('0' + i % 10);
        CHECK_EQ(fs_open(&f, &FS_ROOT, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_write(&f, "text", 4, &n), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        if (i & 1)
            CHECK_EQ(fs_remove(&FS_ROOT, path), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
}
static void sound(void) {
    if (!ramdisk_have_e2fsck())
        return;
    const int bad = ramdisk_e2fsck(&rd, out, sizeof out);
    if (bad)
        printf("e2fsck: %d\n%.600s\n", bad, out);
    CHECK_EQ(bad, 0);
}

TEST(sos_own_format) {
    format();
    mount_it();
    const uint32_t runs = places();
    CHECK(runs >= 1 && runs <= 3);
    work();
    fs_unmount();
    sound();
}

// The block that names the log's blocks is read at the mount and by no commit after it.
TEST(no_commit_reads_the_place) {
    format();
    CHECK(!(get32(inode() + 0x20) & 0x80000));  // a block map, as the format makes it
    mount_it();
    CHECK_EQ(ext4_mount_fs("/")->bdev->bc->cnt, 8u);    // the host's builds: the Pico 2 W's cache
    ext4_mem_set_budget(64u * 1024u);
    work();                                     // what the mount left in the cache is gone
    const uint32_t before = fs_ext4_group_stats().commits;
    watched = get32(inode() + 0x28 + 12 * 4);
    seen = 0;
    for (unsigned i = 0; i < 3; i++) {
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/dir"), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(fs_remove(&FS_ROOT, "/dir"), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
    }
    CHECK(fs_ext4_group_stats().commits >= before + 6);
    CHECK_EQ(seen, 0u);
    watched = 0;
    ext4_mem_set_budget(0);
    fs_unmount();
    sound();
}

// A log in more pieces than are kept: the rest is looked up.
TEST(a_log_in_many_pieces) {
    format();
    uint8_t *names = rd.image + (uint64_t)get32(inode() + 0x28 + 12 * 4) * B;
    for (unsigned i = 3; i < 60; i += 7) {      // pairs change places
        uint8_t was[4];
        memcpy(was, names + 4 * i, 4);
        memcpy(names + 4 * i, names + 4 * (i + 500), 4);
        memcpy(names + 4 * (i + 500), was, 4);
    }
    mount_it();
    CHECK_EQ(places(), (uint32_t)JBD_RUNS);
    for (unsigned i = 0; i < 8; i++)            // through the pieces, and round
        work();
    fs_unmount();
    sound();
    mount_it();
    CHECK_EQ(places(), (uint32_t)JBD_RUNS);
    fs_unmount();
}

// A computer's journal: extents.
TEST(a_log_of_mke2fs) {
    char cmd[512], name[] = "/tmp/sos-ext4-place-XXXXXX";
    const int fd = mkstemp(name);
    CHECK(fd >= 0);
    snprintf(cmd, sizeof cmd, "truncate -s %u %s && mkfs.ext4 -q -F -b 4096 -I 256 -i 262144 "
             "-J size=4 -O ^64bit,^flex_bg,^metadata_csum,^metadata_csum_seed,^orphan_file,"
             "^huge_file,^dir_nlink,^extra_isize,^ext_attr,^resize_inode %s >/dev/null 2>&1",
             BYTES, name, name);
    CHECK_EQ(system(cmd), 0);
    FILE *f = fdopen(fd, "r");
    CHECK(f && fread(rd.image, 1, BYTES, f) == BYTES);
    if (f)
        fclose(f);
    remove(name);
    CHECK(get32(inode() + 0x20) & 0x80000);
    mount_it();
    CHECK(places() >= 1);
    work();
    fs_unmount();
    sound();
}

TEST_MAIN(
    if (!ramdisk_open(&rd, BYTES))
        return 1;
    real_bread = rd.bd.bdif->bread;
    rd.bd.bdif->bread = bread;
    RUN(sos_own_format);
    RUN(no_commit_reads_the_place);
    RUN(a_log_in_many_pieces);
    if (ramdisk_have_e2fsck())
        RUN(a_log_of_mke2fs);
    ramdisk_close(&rd);
)
