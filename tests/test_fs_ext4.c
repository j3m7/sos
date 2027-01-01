// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The lwext4 backend (src/fs/fs_ext4.c) where test_fs_layer.c's shared tests don't reach it,
// through the layer on an ext4 RAM disk (tests/ext4_ramdisk.c):
//   - read-only after an error (decisions 32 and 34): a card that fails its writes, every
//     allocation of a spread of calls failed in turn, a later transaction refused by the budget,
//     damage found by a call that writes. While read-only, writes are FS_ROFS, reads go on (the
//     first that needs room empties the cache, which then matches the card), a written handle
//     closes with FS_ROFS, and the unmount writes nothing; the next mount's recovery leaves a
//     volume e2fsck calls clean;
//   - the budget refusing at a transaction's start (decision 33), and the reserve it keeps,
//     measured over a workload through the layer (`--reserve` prints the figure);
//   - the volume calls (fs/fs_vol.h): mount, refusal, format, the volume's figures.
//
// `test_fs_ext4 --reserve` runs only the measurement and prints the most one transaction
// allocated.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
#include <ext4_balloc.h>
#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_dir.h>
#include <ext4_block_group.h>
#include <ext4_dir_idx.h>
#include <ext4_extent.h>
#include <ext4_fs.h>
#include <ext4_hash.h>
#include <ext4_inode.h>
#include <ext4_journal.h>
#include <ext4_types.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define IMAGE_BYTES (16u << 20)         // one block group
#define LARGE_BYTES (640u << 20)        // five (large_card())
#define GROUPS8_BYTES (1024u << 20)     // eight

static ramdisk_t rd;
static uint8_t *formatted;
static int64_t clock_now = 1700000000;

static fs_time_t now(void) {
    return fs_time_s(clock_now);
}

static uint32_t ticks_now;              // the group's age clock; a case moves it by hand

static uint32_t ticks(void) {
    return ticks_now;
}

// The driver's part of a sync (fs_ext4_device_t.flush): counted, and failing when a case says.
static unsigned flushes;
static bool flush_fails;

static bool flush(void) {
    flushes++;
    return !flush_fails;
}

static const ext4_format_params_t *test_params = &ext4_format_default;

static fs_ext4_device_t device(const ext4_format_params_t *p) {
    return (fs_ext4_device_t){
        .bd = &rd.bd,
        .params = p,
        .bytes = rd.bytes,
        .read = ramdisk_shape_read,
        .read_ctx = &rd,
        .now = now,
        .ticks_ms = ticks,
        .flush = flush,
    };
}

static void mount_or_die(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "test_fs_ext4: no mount: %s (%d) %s\n", why.words ? why.words : "",
                why.code, refusal);
        exit(1);
    }
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
}

// The cases down to the grouping ones are about one call's transaction: what a failure inside
// it leaves, what the budget refuses, what a cut replays. They run with grouping off, where a
// call's transaction is its own, as it was before §16; setup_grouped() is for the rest.
static const fs_ext4_group_t group_off = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS,
                                           FS_EXT4_GROUP_BLOCKS };

// A freshly formatted card, mounted, nothing failing.
static void setup(void) {
    fs_ext4_group_set(&group_off);
    ext4_mem_set_budget(0);
    ramdisk_heap = ramdisk_heap_runs = 0;
    ramdisk_alloc_fail_at = 0;
    rd.fail_write_from = rd.fail_write_count = 0;
    flush_fails = false;
    if (!formatted) {
        if (!ramdisk_open(&rd, IMAGE_BYTES))
            exit(1);
        fs_ext4_device_t d = device(test_params);
        fs_ext4_attach(&d);
        fs_init(&fs_ext4_backend);
        fs_why_t why = { 0 };
        if (fs_format(NULL, 0, &why) != FS_OK) {
            fprintf(stderr, "test_fs_ext4: format: %s (%d)\n", why.words, why.code);
            exit(1);
        }
        formatted = malloc(IMAGE_BYTES);
        if (!formatted)
            exit(1);
        memcpy(formatted, rd.image, IMAGE_BYTES);
    } else {
        fs_unmount();
        memcpy(rd.image, formatted, IMAGE_BYTES);
        fs_ext4_device_t d = device(test_params);
        fs_ext4_attach(&d);
    }
    fs_init(&fs_ext4_backend);
    mount_or_die();
}

// e2fsck's word on the image, unmounted (0: clean, or no e2fsck here).
static int fsck(void) {
    if (!ramdisk_have_e2fsck())
        return 0;
    static char out[4096];
    int status = ramdisk_e2fsck(&rd, out, sizeof out);
    if (status != 0)
        fprintf(stderr, "%s: e2fsck -fn says %d:\n%s\n", test_current, status, out);
    return status;
}

// Let go, mounted again (the journal replayed), let go cleanly, and checked.
static void recover_and_check(void) {
    fs_unmount();
    mount_or_die();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

static fs_err_t write_file(const char *path, const void *data, size_t n) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    size_t put = 0;
    err = fs_write(&f, data, n, &put);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_USER, path, &st) == FS_OK;
}

static uint8_t big[512u << 10];

static void fill_big(void) {
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 7 + (i >> 9));
}

// The card fails every write from the next one on.
static void card_fails_writes(void) {
    rd.fail_write_from = rd.writes + 1;
    rd.fail_write_count = UINT64_MAX / 2;
}

static void card_works(void) {
    rd.fail_write_from = rd.fail_write_count = 0;
    rd.fail_read_from = rd.fail_read_count = 0;
}

// While read-only: the calls that write are FS_ROFS and change nothing.
static void writes_refused(void) {
    fs_file_t f;
    CHECK_EQ(fs_mkdir(&FS_USER, "/ro-dir"), FS_ROFS);
    CHECK_EQ(fs_open(&f, &FS_USER, "/ro-new", FS_O_WRITE | FS_O_CREATE), FS_ROFS);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/", fs_time_s(1600000000)), FS_ROFS);
    CHECK(!exists("/ro-dir"));
}

// Cached blocks that differ from the card: once the cache was emptied while read-only
// (decision 32), what it holds came from the card, so none may. The cache's tree functions are
// lwext4's own (static there), generated here again to walk it.
static int lba_cmp(struct ext4_buf *a, struct ext4_buf *b) {
    return a->lba < b->lba ? -1 : a->lba > b->lba;
}
RB_GENERATE_INTERNAL(ext4_buf_lba, ext4_buf, lba_node, lba_cmp, static inline __attribute__((unused)))

static unsigned cache_differs(void) {
    struct ext4_buf *b;
    unsigned differ = 0;
    RB_FOREACH(b, ext4_buf_lba, &rd.bd.bc->lba_root) {
        if (!ext4_bcache_test_flag(b, BC_UPTODATE))
            continue;
        if (ext4_bcache_test_flag(b, BC_DIRTY) ||
            memcmp(b->data, rd.image + b->lba * rd.bd.lg_bsize, rd.bd.lg_bsize))
            differ++;
    }
    return differ;
}

// --- handles --------------------------------------------------------------------------------

// A seek past the end that fails leaves the handle's position.
TEST(failed_extension_keeps_position) {
    setup();
    CHECK_EQ(write_file("/f", "0123456789", 10), FS_OK);
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&w, 5), FS_OK);
    ext4_cache_trim("/", true);
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    ext4_mem_set_budget(m.now + FS_EXT4_RESERVE_WRITE - 1);     // no room for a transaction
    CHECK_EQ(fs_seek(&w, 100000), FS_NOMEM);
    ext4_mem_set_budget(0);
    CHECK_EQ(fs_tell(&w), 5);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_close(&w), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// fs_heap_growth() is the backend's figure (#1372): ext4's SRAM growth under its budget, none
// without one.
TEST(the_layer_reports_ext4s_growth) {
    setup();
    CHECK_EQ(fs_heap_growth(0), 0);                     // no budget
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    ext4_mem_set_budget(m.now + 100 * 1024);
    CHECK_EQ(fs_heap_growth(0), 100 * 1024);            // as a Pico 2 W: all of the room
    CHECK_EQ(fs_heap_growth(0), ext4_mem_sram_growth(0));
    ramdisk_pool_free = 8u << 20;                       // as a Plus 2 W: the small part only
    size_t small, bigs;
    ext4_mem_growth(&small, &bigs);
    CHECK_EQ(fs_heap_growth(0), small);
    CHECK(small < 100 * 1024 && bigs > 0);
    CHECK_EQ(fs_heap_growth(8u << 20), small + bigs);   // the caller takes the whole pool first
    ramdisk_pool_free = 0;
    ext4_mem_set_budget(0);
}

// A stale directory handle (its directory removed and made again) has no size.
TEST(stale_directory_size) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK(fs_dir_size(&d) > 0);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_dir_size(&d), 0);
    fs_stat_t st;
    CHECK_EQ(fs_readdir(&d, &st), FS_STALE);
    fs_closedir(&d);
}

// The link count of the inode `ino`, in the image of an unmounted card.
static uint8_t *links_of(uint32_t ino) {
    const uint8_t *sb = rd.image + 1024;
    uint32_t per, table, block = 4096;
    memcpy(&per, sb + 0x28, 4);
    memcpy(&table, rd.image + block + (ino - 1) / per * 32 + 8, 4);
    return rd.image + (uint64_t)table * block + (ino - 1) % per * 256 + 0x1A;
}

static void set_links(const char *path, uint16_t links) {
    uint32_t ino = 0;
    struct ext4_inode inode;
    CHECK_EQ(ext4_raw_inode_fill(path, &ino, &inode), EOK);
    fs_unmount();
    memcpy(links_of(ino), &links, 2);
    mount_or_die();
}

// A directory with all the subdirectories its link count can hold takes no more, made or moved
// there: one more would set the volume's dir_nlink flag, and the next mount refuse the card. The
// count is written into the image: 65,000 real ones take long.
TEST(a_directory_full_of_subdirectories) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/big"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/other"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/other/in"), FS_OK);
    set_links("/big", EXT4_LINK_MAX - 2);
    CHECK_EQ(fs_mkdir(&FS_USER, "/big/last"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/big/more"), FS_NOSPC);
    CHECK_EQ(fs_rename(&FS_USER, "/other", "/big/other", 0), FS_NOSPC);
    // Within it too: the new name comes before the old one goes.
    CHECK_EQ(fs_rename(&FS_USER, "/big/last", "/big/first", 0), FS_NOSPC);
    CHECK(!exists("/big/more") && !exists("/big/other") && exists("/other/in"));
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(write_file("/big/file", "x", 1), FS_OK);           // a file isn't counted
    CHECK_EQ(write_file("/f", "x", 1), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/f", "/big/f", 0), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/big/last/below"), FS_OK);     // another directory's count
    CHECK_EQ(fs_remove(&FS_USER, "/big/last/below"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/big/last"), FS_OK);          // and one gone makes room for one
    CHECK_EQ(fs_rename(&FS_USER, "/other", "/big/other", 0), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/big/more"), FS_NOSPC);
    fs_unmount();
    mount_or_die();                                             // the card is still SOS's
    // 1 is ext4's "more than can be counted".
    set_links("/big", 1);
    CHECK_EQ(fs_mkdir(&FS_USER, "/big/more"), FS_NOSPC);
    fs_unmount();
    mount_or_die();
}

// --- read-only after an error ---------------------------------------------------------------

// A card that stops taking writes in the middle of a call: the call fails, the card is
// read-only, and the unmount writes nothing. When its commit fails, the lost mkdir leaves nothing
// in the cache. When the writes after the commit do, 7 of the cache's 8 blocks stay dirty: the
// first read that needs room drops them all unwritten (decision 32). Reads then see the card:
// "/a" as written, no "/d".
//
// `after` writes of the mkdir reach the card, and `dropped` blocks are left in the cache by it: none
// when its commit failed, all it changed when they couldn't be written to their places.
static void readonly_after(uint64_t after, uint32_t dropped) {
    setup();
    CHECK_EQ(write_file("/a", "kept", 4), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    card_fails_writes();
    rd.fail_write_from += after;
    fs_err_t err = fs_mkdir(&FS_USER, "/d");
    CHECK(err != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK_EQ(fs_ext4_dropped(), 0);             // nothing needed room yet
    CHECK(!fs_ext4_drained());
    card_works();                               // the card is fine again: still read-only
    writes_refused();
    uint64_t before = rd.writes;
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_NOENT);
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.size, 4);
    CHECK_EQ(fs_ext4_dropped(), dropped);       // the block in use too
    CHECK_EQ(fs_ext4_drained(), dropped != 0);
    CHECK_EQ(cache_differs(), 0);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_OK);
    char buf[8];
    size_t n = 0;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 4);
    CHECK(!memcmp(buf, "kept", 4));
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);   // still, until the next mount
    CHECK_EQ(rd.writes, before);                // the drop wrote nothing
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);                // no journal stop, no flush, no superblock
    recover_and_check();
    mount_or_die();
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.size, 4);
    CHECK_EQ(exists("/d"), dropped != 0);       // committed: the replay finished it
}

TEST(readonly_after_write_failure) {
    readonly_after(0, 0);
    readonly_after(9, 7);                       // the log's: a descriptor, 7 blocks, the commit
}

// On a read-only card no change can be made, so none takes a file from its readers (ext4.md §4.3).
TEST(readonly_leaves_the_readers) {
    setup();
    const fs_cred_t bob = { .uid = 1002, .gid = 1002 };
    CHECK_EQ(write_file("/a", "kept", 4), FS_OK);
    CHECK_EQ(write_file("/b", "new", 3), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_file_t r, w;
    CHECK_EQ(fs_open(&r, &bob, "/a", FS_O_READ), FS_OK);
    card_fails_writes();
    CHECK(fs_mkdir(&FS_USER, "/d") != FS_OK);
    card_works();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK_EQ(fs_open(&w, &FS_ROOT, "/a", FS_O_WRITE), FS_ROFS);
    CHECK_EQ(fs_open(&w, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_ROFS);
    CHECK_EQ(fs_remove(&FS_ROOT, "/a"), FS_ROFS);
    CHECK_EQ(fs_rename(&FS_ROOT, "/a", "/c", 0), FS_ROFS);
    CHECK_EQ(fs_rename(&FS_ROOT, "/b", "/a", FS_RENAME_REPLACE), FS_ROFS);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/a", 0, 0), FS_ROFS);
    char buf[8];
    size_t n;
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 4);
    CHECK_EQ(fs_close(&r), FS_OK);
}

// A written handle closes with FS_ROFS and stamps nothing; its slot is free afterwards.
TEST(readonly_close_of_written_handle) {
    setup();
    fs_file_t w, r;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&w, "abc", 3, &n), FS_OK);
    card_fails_writes();
    CHECK(fs_mkdir(&FS_USER, "/d") != FS_OK);
    card_works();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK_EQ(fs_write(&w, "d", 1, &n), FS_ROFS);
    CHECK_EQ(fs_sync(&w), FS_ROFS);
    CHECK_EQ(fs_truncate(&w), FS_ROFS);
    CHECK_EQ(fs_seek(&w, 100), FS_ROFS);        // past the end: an extension, refused
    CHECK_EQ(fs_close(&w), FS_ROFS);
    CHECK_EQ(fs_close(&w), FS_STALE);           // closed all the same
    recover_and_check();
    mount_or_die();
    CHECK_EQ(fs_open(&r, &FS_USER, "/w", FS_O_READ), FS_OK);
    char buf[4];
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 3);                             // what was written before the failure
    CHECK_EQ(fs_close(&r), FS_OK);
}

// Reads go on while read-only when the failure left the cache free: here a write of whole blocks
// of data, which go to the card from the caller's buffer, failed before its transaction
// committed. Every block of another file reads back, nothing reaches the card, a handle that
// wrote nothing closes as ever, and the volume recovers.
TEST(readonly_reads_go_on) {
    setup();
    fill_big();
    CHECK_EQ(write_file("/big", big, sizeof big), FS_OK);
    CHECK_EQ(write_file("/w", big, 0), FS_OK);  // there before: an open that makes it is a change
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE | FS_O_CREATE), FS_OK);
    card_fails_writes();
    size_t n = 0;
    CHECK(fs_write(&w, big, 256u << 10, &n) != FS_OK);
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    uint64_t landed = rd.writes - rd.fail_write_from + 1;   // every write since: refused
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/big", FS_O_READ), FS_OK);
    static uint8_t buf[4096];
    unsigned ok = 0, refused = 0;
    for (;;) {
        fs_err_t err = fs_read(&r, buf, sizeof buf, &n);
        if (err == FS_ROFS) {
            refused++;
            break;
        }
        CHECK_EQ(err, FS_OK);
        if (err != FS_OK || n == 0)
            break;
        CHECK(!memcmp(buf, big + (fs_tell(&r) - n), n));
        ok++;
    }
    CHECK_EQ(ok, sizeof big / sizeof buf);
    CHECK_EQ(refused, 0);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);              // nothing written through it
    CHECK_EQ(rd.writes - rd.fail_write_from + 1, landed);   // the glue saw no write at all
    card_works();
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);
    recover_and_check();
}

// A call that changes something, run on a card prepared by `prep`.
typedef struct {
    const char *name;
    void (*prep)(void);
    fs_err_t (*run)(void);
} op_t;

static uint8_t mb3[3u << 20];

static void prep_files(void) {
    fill_big();
    CHECK_EQ(write_file("/f", big, 200u << 10), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/g", "g", 1), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(write_file("/r", big + 1, 64u << 10), FS_OK);
}

// Reads until one needs room in the cache.
static void press_cache(void) {
    for (uint64_t lba = 200; lba < 200 + 2 * rd.bd.bc->cnt; lba++) {
        uint32_t held = rd.bd.bc->ref_blocks;
        struct ext4_block b;
        CHECK_EQ(ext4_block_get(&rd.bd, &b, lba), EOK);
        CHECK_EQ(ext4_block_set(&rd.bd, &b), EOK);
        if (rd.bd.bc->ref_blocks <= held)
            return;                             // room was made
    }
    CHECK(!"no read needed room");
}

// What the read-only card still reads: "/r", which no call above touches, whole, and the root's
// listing. Each says FS_OK, the cache making room by dropping blocks it can't write (decision
// 32), and nothing reaches the card.
static void reads_go_on(void) {
    uint64_t writes = rd.writes;
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/r", FS_O_READ), FS_OK);
    static uint8_t buf[64u << 10];
    size_t n = 0;
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, sizeof buf);
    CHECK(!memcmp(buf, big + 1, sizeof buf));
    CHECK_EQ(fs_close(&r), FS_OK);
    fs_dir_t d;
    fs_stat_t st;
    unsigned seen = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        seen++;
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK(seen >= 3);                           // "/r", "/e", "lost+found" at least
    CHECK_EQ(rd.writes, writes);
}

static fs_err_t op_create(void) {
    return write_file("/d/new", big, 64u << 10);
}

static fs_err_t op_mkdir(void) {
    return fs_mkdir(&FS_USER, "/d/sub");
}

static fs_err_t op_rename(void) {
    return fs_rename(&FS_USER, "/d/g", "/e/g2", 0);
}

static fs_err_t op_rename_dir(void) {
    return fs_rename(&FS_USER, "/d", "/e/d", 0);
}

static fs_err_t op_remove(void) {
    return fs_remove(&FS_USER, "/f");
}

static fs_err_t op_remove_dir(void) {
    return fs_remove(&FS_USER, "/e");
}

static fs_err_t op_truncate(void) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_WRITE);
    if (err != FS_OK)
        return err;
    err = fs_seek(&f, 5000);
    if (err == FS_OK)
        err = fs_truncate(&f);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static fs_err_t op_extend(void) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, "/d/g", FS_O_WRITE);
    if (err != FS_OK)
        return err;
    err = fs_seek(&f, 40000);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static fs_err_t op_times(void) {
    return fs_set_times(&FS_USER, "/d/g", fs_time_s(1500000000));
}

// A file of 1.5 MB, long enough to be removed in the background (decision 29).
static void prep_long(void) {
    prep_files();
    CHECK_EQ(write_file("/long", mb3, 3u << 19), FS_OK);
}

static void prep_queued(void) {
    prep_long();
    CHECK_EQ(fs_remove(&FS_USER, "/long"), FS_OK);
}

static fs_err_t op_remove_long(void) {
    return fs_remove(&FS_USER, "/long");
}

static fs_err_t op_step(void) {
    bool more = false;
    return fs_background(&more);
}

static fs_err_t op_empty_long(void) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, "/long", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    return fs_close(&f);
}

static fs_err_t op_replace(void) {
    return fs_rename(&FS_USER, "/f", "/long", FS_RENAME_REPLACE);
}

#define RECORDS_BLOCK (8 + 8 * sizeof(struct ext4_buf))   // 8 slots and their map

static const op_t ops[] = {
    { "create and write 64 KB", prep_files, op_create },
    { "mkdir", prep_files, op_mkdir },
    { "rename a file", prep_files, op_rename },
    { "rename a directory", prep_files, op_rename_dir },
    { "remove 200 KB", prep_files, op_remove },
    { "remove a directory", prep_files, op_remove_dir },
    { "truncate", prep_files, op_truncate },
    { "extend by a seek", prep_files, op_extend },
    { "set a time", prep_files, op_times },
    { "remove 1.5 MB to the background", prep_long, op_remove_long },
    { "a background step", prep_queued, op_step },
    { "replace 1.5 MB", prep_long, op_replace },
    { "empty 1.5 MB by a swap", prep_long, op_empty_long },
};

// Every allocation of each call above failed in turn (decision 32's sweep, through the layer).
// None leaves the card read-only (#1662): the call says FS_NOMEM, or got by, and the card is
// writable and clean.
// Without the block for the cache's records (ext4_mem_records()), so that each record's
// allocation is one of those failed.
TEST(allocation_failures) {
    unsigned cases = 0, read_only = 0;
    setup();
    ramdisk_refuse = RECORDS_BLOCK;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        setup();
        ops[i].prep();
        uint64_t before = ramdisk_allocs;
        CHECK_EQ(ops[i].run(), FS_OK);
        uint64_t allocs = ramdisk_allocs - before;
        for (uint64_t k = 1; k <= allocs; k++) {
            setup();
            ext4_mem_stats_t m;
            ext4_mem_stats(&m);
            CHECK_EQ(m.record_slots, 0);
            ops[i].prep();
            ramdisk_alloc_fail_at = ramdisk_allocs + k;
            fs_err_t err = ops[i].run();
            ramdisk_alloc_fail_at = 0;
            cases++;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE || (err != FS_OK && err != FS_NOMEM)) {
                fprintf(stderr, "%s, allocation %llu: %s, read-only %d\n", ops[i].name,
                        (unsigned long long)k, fs_strerror(err), (int)fs_ext4_read_only());
                read_only++;
            }
            CHECK_EQ(fs_mkdir(&FS_USER, "/after"), FS_OK);
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
    }
    ramdisk_refuse = 0;
    printf("  allocation failures: %u cases\n", cases);
    CHECK_EQ(read_only, 0u);            // what a call may take is held from its start (#1662)
}

// --- the budget (decision 33) ---------------------------------------------------------------

static size_t held(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    return s.now;
}

// What lwext4 holds beyond its cache's clean blocks, which the backend gives back before it
// refuses anything (room_for()).
static size_t held_trimmed(void) {
    ext4_cache_trim("/", true);
    return held();
}

TEST(budget_refuses_at_the_start) {
    setup();
    ext4_mem_set_budget(held_trimmed() + FS_EXT4_RESERVE_JOIN - 1);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOMEM);
    CHECK_EQ(write_file("/f", "x", 1), FS_NOMEM);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);    // nothing had changed
    CHECK(!exists("/d"));
    CHECK(!exists("/f"));
    ext4_mem_set_budget(held_trimmed() + FS_EXT4_RESERVE_JOIN);  // exactly the reserve: it starts
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    ext4_mem_set_budget(0);
    CHECK_EQ(write_file("/f", "x", 1), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The clean blocks lwext4's cache holds are memory a transaction may take: with the cache full
// of them the room is short, and the reserve is asked for after they are given back, not
// refused (the soak that put dev-1 read-only started with a cache like this one).
TEST(the_clean_cache_is_given_back_for_the_reserve) {
    setup();
    char path[32];
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/f%03d", i);
        CHECK_EQ(write_file(path, "x", 1), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    size_t base = held_trimmed();
    CHECK(base < 8 * 1024);                             // lwext4's idle floor: 4,104 here
    fs_stat_t st;
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/f%03d", i);
        CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    }
    CHECK(held() > base);                               // the cache holds blocks again
    ext4_mem_set_budget(base + FS_EXT4_RESERVE_JOIN);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/g", "x", 1), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A later transaction of a call refused. If an earlier one changed something, the call's work is
// part done, which is a failure inside it, and the card read-only; if none did, nothing was done
// and the card stays writable. Emptying a 3 MB file with a second name as it opens truncates in
// 1 MB steps, a transaction each; removing an empty directory runs three, of
// which only the last, the unlink, changes anything. A long removal (decision 29) makes the
// removal directory, then renames the file into it: two calls, each refused at its start.
static int (*backend_hook)(void);
static unsigned hook_calls, refuse_at;
static unsigned run_background(void);

static int refuse_nth(void) {
    if (++hook_calls == refuse_at)
        ext4_mem_set_budget(1);
    return backend_hook();
}

static fs_err_t refused_at(unsigned n, fs_err_t (*run)(void)) {
    backend_hook = ext4_trans_start_hook;
    ext4_trans_start_hook = refuse_nth;
    hook_calls = 0;
    refuse_at = n;
    fs_err_t err = run();
    ext4_trans_start_hook = backend_hook;
    ext4_mem_set_budget(0);
    CHECK(hook_calls >= n);
    return err;
}

static fs_err_t remove_big(void) {
    return fs_remove(&FS_USER, "/big");
}

static fs_err_t empty_big(void) {
    return write_file("/big", "", 0);
}

static fs_err_t remove_empty(void) {
    return fs_remove(&FS_USER, "/e");
}

TEST(budget_refuses_partway) {
    memset(mb3, 0x5A, sizeof mb3);
    fs_stat_t st;
    // Emptying a file with a second name, so that it is cut in place (#1297): the first step
    // refused, nothing is done.
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(ext4_flink("/big", "/big2"), EOK);
    CHECK_EQ(refused_at(1, empty_big), FS_NOMEM);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
    CHECK_EQ(st.size, sizeof mb3);
    // The second: the first 1 MB step was done.
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(ext4_flink("/big", "/big2"), EOK);
    CHECK_EQ(refused_at(2, empty_big), FS_NOMEM);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);    // each step is a call of its own (#1513)
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    mount_or_die();
    CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);    // part done: still there, shorter
    CHECK(st.size < sizeof mb3);
    // Emptying it with one name: the swap (#1297), four calls of a transaction each (the removal
    // directory, the new file made with the old one's mode and owner, its time, the replace),
    // each refused at its start. The file is as it was, and a new file left in the removal
    // directory goes in the background.
    for (unsigned n = 1; n <= 4; n++) {
        setup();
        CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
        CHECK_EQ(refused_at(n, empty_big), FS_NOMEM);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
        CHECK_EQ(st.size, sizeof mb3);
        CHECK_EQ(run_background(), n >= 3 ? 1 : 0);
        CHECK_EQ(empty_big(), FS_OK);
        CHECK_EQ(run_background(), 3);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    // A long removal, refused at the removal directory's making and at the rename.
    for (unsigned n = 1; n <= 2; n++) {
        setup();
        CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
        CHECK_EQ(refused_at(n, remove_big), FS_NOMEM);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
        CHECK_EQ(st.size, sizeof mb3);
        CHECK_EQ(remove_big(), FS_OK);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    // An empty directory's removal, refused at its second and third.
    for (unsigned n = 2; n <= 3; n++) {
        setup();
        CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
        CHECK_EQ(refused_at(n, remove_empty), FS_NOMEM);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK(exists("/e"));
        CHECK_EQ(remove_empty(), FS_OK);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// --- the background removal (decision 29) ---------------------------------------------------

// The removal directory's own blocks, which stay once a removal made it.
static const uint64_t rm_dir_bytes = 2 * 4096;

static uint64_t free_now(void) {
    uint64_t total = 0, free_bytes = 0;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    return free_bytes;
}

// fs_background() until it says there is no more: the calls that did a step.
static unsigned run_background(void) {
    unsigned steps = 0;
    for (bool more = true; more;) {
        CHECK_EQ(fs_background(&more), FS_OK);
        if (more)
            steps++;
        if (steps > 5000) {
            CHECK(!"fs_background() without end");
            break;
        }
    }
    return steps;
}

// Whether the root's listing shows `name`.
static bool listed(const char *name) {
    fs_dir_t d;
    fs_stat_t st;
    bool seen = false;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        seen |= !strcmp(st.name, name);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    return seen;
}

TEST(long_removal_in_the_background) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    CHECK_EQ(run_background(), 0);              // the mount looked: nothing queued
    uint64_t free0 = free_now() - rm_dir_bytes;
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    uint64_t free1 = free_now();
    CHECK(free1 + sizeof mb3 <= free0 + rm_dir_bytes);
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);
    CHECK(!exists("/big"));
    CHECK(!listed(".removing"));
    CHECK(free_now() <= free1);                 // its space not back yet
    // 3 MB in 1 MB steps: two cuts and the removal of the last.
    CHECK_EQ(run_background(), 3);
    CHECK_EQ(free_now(), free0);
    CHECK_EQ(fs_ext4_removal_refused(), 0);
    // A short file goes in the call.
    CHECK_EQ(write_file("/small", mb3, 100u << 10), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/small"), FS_OK);
    CHECK_EQ(run_background(), 0);
    CHECK_EQ(free_now(), free0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The removal directory is the backend's: no path reaches it, and the root's listing leaves it
// out. One of the same name elsewhere is an ordinary name.
TEST(removal_directory_is_hidden) {
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);       // makes it, with a file in it
    fs_stat_t st;
    fs_file_t f;
    fs_dir_t d;
    CHECK_EQ(fs_stat(&FS_USER, "/.removing", &st), FS_ACCES);
    CHECK_EQ(fs_stat(&FS_USER, "/.removing/0", &st), FS_ACCES);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/.removing", &st), FS_ACCES);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/.removing"), FS_ACCES);
    CHECK_EQ(fs_open(&f, &FS_USER, "/.removing/0", FS_O_READ), FS_ACCES);
    CHECK_EQ(fs_open(&f, &FS_USER, "/.removing/x", FS_O_WRITE | FS_O_CREATE), FS_ACCES);
    CHECK_EQ(fs_mkdir(&FS_USER, "/.removing"), FS_ACCES);
    CHECK_EQ(fs_remove(&FS_USER, "/.removing/0"), FS_ACCES);
    CHECK_EQ(fs_remove(&FS_USER, "/.removing"), FS_ACCES);
    CHECK_EQ(write_file("/g", "x", 1), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/g", "/.removing/g", 0), FS_ACCES);
    CHECK_EQ(fs_rename(&FS_USER, "/.removing/0", "/h", 0), FS_ACCES);
    CHECK_EQ(fs_rename(&FS_USER, "/.removing", "/h", 0), FS_ACCES);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d/../.removing", &st), FS_ACCES);
    CHECK_EQ(fs_stat(&FS_USER, "//.removing", &st), FS_ACCES);
    CHECK_EQ(fs_stat(&FS_USER, "/\\.removing", &st), FS_NOENT);   // '\' is a name byte
    CHECK_EQ(fs_set_times(&FS_USER, "/.removing", fs_time_s(1600000000)), FS_ACCES);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/.removing"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d/.removing", &st), FS_OK);
    CHECK(!listed(".removing"));
    CHECK(listed("g"));
    CHECK_EQ(run_background(), 3);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// What was queued survives an unmount, a reset and the next mount: each mount looks again.
TEST(removal_goes_on_after_a_mount) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    uint64_t free0 = free_now() - rm_dir_bytes;
    CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(write_file("/b", mb3, 3u << 19), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/b"), FS_OK);
    bool more = false;
    CHECK_EQ(fs_background(&more), FS_OK);              // one step
    CHECK(more);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    mount_or_die();
    CHECK_EQ(fs_background(&more), FS_OK);              // one more, then a reset
    CHECK(more);
    uint8_t *cut = malloc(IMAGE_BYTES);                 // the card as the reset leaves it
    CHECK(cut != NULL);
    if (!cut)
        return;
    memcpy(cut, rd.image, IMAGE_BYTES);
    fs_unmount();
    memcpy(rd.image, cut, IMAGE_BYTES);
    free(cut);
    mount_or_die();
    // /a had 3 steps and /b 2; two were taken.
    CHECK_EQ(run_background(), 3);
    CHECK_EQ(free_now(), free0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    // A card whose queue the mount must find, while nothing is queued before it: the work done,
    // then the card as a reset just after a removal left it.
    setup();
    CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
    cut = malloc(IMAGE_BYTES);
    CHECK(cut != NULL);
    if (!cut)
        return;
    memcpy(cut, rd.image, IMAGE_BYTES);
    CHECK_EQ(run_background(), 3);
    fs_unmount();
    memcpy(rd.image, cut, IMAGE_BYTES);
    free(cut);
    mount_or_die();
    CHECK_EQ(run_background(), 3);
    CHECK_EQ(free_now(), free0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Fills the card with /fill until a write says FS_NOSPC.
static void fill_card(void) {
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/fill", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (;;) {
        size_t put = 0;
        fs_err_t err = fs_write(&f, mb3, 64u << 10, &put);
        if (err != FS_OK) {
            CHECK_EQ(err, FS_NOSPC);
            break;
        }
    }
    CHECK_EQ(fs_close(&f), FS_OK);
}

// On a full card the rename into the removal directory can't take a name, nor the directory be
// made: one step is cut in the call, and the space it frees lets the rest go to the background.
TEST(full_card_removes_a_step_in_the_call) {
    for (int made = 0; made <= 1; made++) {
        setup();
        if (made) {                             // the removal directory there already
            CHECK_EQ(write_file("/x", mb3, sizeof mb3), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/x"), FS_OK);
            CHECK_EQ(run_background(), 3);
        }
        CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
        fill_card();
        uint64_t free1 = free_now();
        CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);
        CHECK(!exists("/big"));
        CHECK(free_now() >= free1 + FS_EXT4_STEP - 8192);       // less the directory's block
        CHECK_EQ(run_background(), 2);
        CHECK(free_now() >= free1 + sizeof mb3 - 8192);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// A step refused at its start (decision 33) leaves the card writable, and backs off: the next
// try after 2 calls, then 4, and so on to 64. The count of refusals in a row is the log's.
TEST(refused_steps_back_off) {
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);
    bool more = false;
    ext4_mem_set_budget(1);
    for (unsigned k = 1; k <= 8; k++) {
        CHECK_EQ(fs_background(&more), FS_NOMEM);
        CHECK(more);
        CHECK_EQ(fs_ext4_removal_refused(), k);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        unsigned wait = 1u << (k < 6 ? k : 6);
        for (unsigned i = 0; i < wait; i++) {
            CHECK_EQ(fs_background(&more), FS_OK);      // waiting: nothing tried
            CHECK(more);
        }
    }
    ext4_mem_set_budget(0);
    CHECK_EQ(run_background(), 3);
    CHECK_EQ(fs_ext4_removal_refused(), 0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// An inode changed behind the backend, as another system could leave it: a flag set, or a size.
static void inode_edit(const char *path, uint32_t flag, const uint64_t *size) {
    ext4_file f;
    CHECK_EQ(ext4_fopen2(&f, path, O_RDONLY), EOK);
    uint32_t ino = f.inode;
    ext4_fclose(&f);
    struct ext4_inode_ref ref;                  // outside the journal, then written at once
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), ino, &ref), EOK);
    if (flag)
        ext4_inode_set_flag(ref.inode, flag);
    if (size)
        ext4_inode_set_size(ref.inode, *size);
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_cache_flush("/"), EOK);
}

// The path of the first entry in the removal directory, read through lwext4 (no path of the
// layer's reaches it); "" when it has none.
static void first_queued(char *path, size_t cap) {
    uint64_t off = 0;
    uint32_t dir = 0, ino = 0;
    uint8_t type = 0;
    char name[256];
    // The directory's inode from its entry in the root.
    for (off = 0; ext4_dir_entry_at("/", EXT4_INODE_ROOT_INDEX, &off, &dir, &type, name) == EOK;)
        if (!strcmp(name, ".removing"))
            break;
    for (off = 0; ext4_dir_entry_at("/", dir, &off, &ino, &type, name) == EOK;)
        if (strcmp(name, ".") && strcmp(name, "..")) {
            snprintf(path, cap, "/.removing/%s", name);
            return;
        }
    path[0] = 0;
}

// An entry no step can remove doesn't hold up the rest. One whose flags forbid cutting it is
// refused in the call, as before, and never queued; one that gets such a flag after it was
// queued is left there, and the files behind it go on.
TEST(queue_goes_past_an_entry_it_cannot_cut) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    uint64_t free0 = free_now() - rm_dir_bytes;
    CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
    inode_edit("/a", EXT4_INODE_FLAG_IMMUTABLE, NULL);
    CHECK(fs_remove(&FS_USER, "/a") != FS_OK);
    CHECK(exists("/a"));
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    // Queued first, then made immutable: left, and /b behind it removed.
    CHECK_EQ(write_file("/q", mb3, 3u << 19), FS_OK);    // 1.5 MB each: the card is 16 MB
    CHECK_EQ(write_file("/b", mb3, 3u << 19), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/q"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/b"), FS_OK);
    char queued[sizeof "/.removing/" + 255];
    first_queued(queued, sizeof queued);
    CHECK(queued[0] != 0);
    inode_edit(queued, EXT4_INODE_FLAG_IMMUTABLE, NULL);
    uint64_t before = free_now();
    CHECK_EQ(run_background(), 2);              // /b's two steps; /q is passed over
    CHECK_EQ(free_now(), before + (3u << 19));
    CHECK(free_now() < free0);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Blocks past a queued file's size go like the others, a step at a time: nothing of them is left,
// and the card stays writable.
TEST(blocks_past_the_size_go_with_the_file) {
    for (uint64_t size = 0; size <= 4096; size += 4096) {
        setup();
        CHECK_EQ(write_file("/first", "x", 1), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/first"), FS_OK);
        run_background();
        CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
        char queued[sizeof "/.removing/" + 255];
        first_queued(queued, sizeof queued);
        const uint64_t before = free_now();
        inode_edit(queued, 0, &size);
        CHECK(run_background() >= 3);
        CHECK(free_now() >= before + sizeof mb3);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        first_queued(queued, sizeof queued);
        CHECK_EQ(queued[0], 0);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// Damages a directory's entry `from` on the unmounted card: a name nothing writes, and inode
// `ino` unless that is 0.
static void odd_name(const char from[2], uint32_t ino) {
    unsigned found = 0;
    for (size_t i = 8; i + 2 <= IMAGE_BYTES; i++) {
        uint8_t *p = rd.image + i;
        if (p[-2] != 2 || p[-1] != EXT4_DE_DIR || memcmp(p, from, 2))
            continue;
        memcpy(p, ".", 2);
        if (ino)
            memcpy(p - 8, &ino, 4);
        found++;
    }
    CHECK(found > 0);
}

static uint32_t inode_of(const char *path) {
    ext4_dir d;
    CHECK_EQ(ext4_dir_open(&d, path), EOK);
    uint32_t ino = d.f.inode;
    ext4_dir_close(&d);
    return ino;
}

// Whatever the name of a directory's only entry, the directory isn't empty: refused, with
// nothing changed. Also when that entry is the directory itself, and in the removal directory,
// where it is passed over.
TEST(directory_with_an_odd_name_is_not_empty) {
    for (int itself = 0; itself < 2; itself++) {
        for (int queued = 0; queued < 2; queued++) {
            const char *dir = queued ? "/.removing/d" : "/d";
            char sub[32], file[40];
            snprintf(sub, sizeof sub, "%s/qz", dir);
            snprintf(file, sizeof file, "%s/f", sub);
            setup();
            if (queued)
                ext4_dir_mk("/.removing");      // there already, or made here
            CHECK_EQ(ext4_dir_mk(dir), EOK);
            CHECK_EQ(ext4_dir_mk(sub), EOK);
            ext4_file f;
            CHECK_EQ(ext4_fopen(&f, file, "wb"), EOK);
            CHECK_EQ(ext4_fclose(&f), EOK);
            uint32_t ino = inode_of(dir);
            fs_unmount();
            odd_name("qz", itself ? ino : 0);
            mount_or_die();
            uint64_t before = free_now();
            if (queued)
                CHECK_EQ(run_background(), 0);
            else
                CHECK_EQ(fs_remove(&FS_SYSTEM, dir), FS_NOTEMPTY);
            CHECK_EQ(ext4_dir_rm(dir), ENOTEMPTY);
            CHECK_EQ(inode_of(dir), ino);
            CHECK_EQ(free_now(), before);
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            fs_unmount();
        }
    }
}

// A file with another name is only unlinked: its blocks stay with the other name.
TEST(linked_file_is_unlinked) {
    setup();
    CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(ext4_flink("/a", "/b"), EOK);
    uint64_t free1 = free_now();
    CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(run_background(), 0);
    CHECK_EQ(free_now(), free1);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/b", &st), FS_OK);
    CHECK_EQ(st.size, sizeof mb3);
    CHECK_EQ(fs_remove(&FS_USER, "/b"), FS_OK);         // the last name: the background's
    CHECK_EQ(run_background(), 3);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A replace hands the file it displaces to the background when it is long, and removes it at
// once when it is short.
TEST(replace_displaces_to_the_background) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    uint64_t free0 = free_now() - rm_dir_bytes;
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(write_file("/new", "new", 3), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/new", "/big", FS_RENAME_REPLACE), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
    CHECK_EQ(st.size, 3);
    CHECK(!exists("/new"));
    CHECK_EQ(run_background(), 3);
    CHECK_EQ(write_file("/new", "newer", 5), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/new", "/big", FS_RENAME_REPLACE), FS_OK);
    CHECK_EQ(run_background(), 0);
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);
    CHECK_EQ(free_now(), free0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- emptying a long file (#1297) -------------------------------------------------------------

// An emptying open of a file whose blocks reach past one step swaps in a new empty file with
// the old one's mode, owner and time (a new identity), and the old one's blocks go in the
// background. The open's handle is on the new file.
// The file's owner, whose file mode 0640 lets it write.
static const fs_cred_t BIG_OWNER = {.uid = 1001, .gid = 1002};

TEST(long_truncating_open_swaps) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    uint64_t free0 = free_now() - rm_dir_bytes;
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/big", 0640), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/big", 1001, 1002), FS_OK);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/big",
                          (fs_time_t){ .sec = 1600000000, .nsec = 123456789 }), FS_OK);
    fs_stat_t before, now_st;
    CHECK_EQ(fs_stat(&FS_USER, "/big", &before), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &BIG_OWNER, "/big", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_size(&f), 0);
    fs_id_t id;
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK(id.ino != before.id.ino || id.gen != before.id.gen);
    CHECK_EQ(fs_stat(&FS_USER, "/big", &now_st), FS_OK);
    CHECK_EQ(now_st.size, 0);
    CHECK(now_st.id.ino == id.ino && now_st.id.gen == id.gen);
    CHECK_EQ(now_st.mode, 0640);
    CHECK_EQ(now_st.uid, 1001);
    CHECK_EQ(now_st.gid, 1002);
    CHECK_EQ(now_st.mtime.sec, 1600000000);
    CHECK_EQ(now_st.mtime.nsec, 123456789);
    CHECK(!listed(".removing"));
    size_t put = 0;
    CHECK_EQ(fs_write(&f, "short", 5, &put), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/big", &now_st), FS_OK);
    CHECK_EQ(now_st.size, 5);
    CHECK_EQ(now_st.mtime.sec, clock_now);          // stamped at its close, as an emptied file is
    CHECK_EQ(run_background(), 3);              // the old 3 MB, as a removal frees them
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/big"), FS_OK);
    CHECK_EQ(free_now(), free0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The open-file table follows the swap: a reader of the file makes the emptying open FS_BUSY
// (nothing swapped); with other files open, the table takes the new file's key, so a second
// writer is refused and the old key holds nothing. A reader of a log file stands aside and is
// revoked, as for any rewrite, and never reads the old blocks the background cuts.
TEST(swap_with_files_open) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/log"), FS_OK);
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(write_file("/other", "o", 1), FS_OK);
    fs_stat_t before, st;
    CHECK_EQ(fs_stat(&FS_USER, "/big", &before), FS_OK);
    fs_file_t r, w, w2, other;
    CHECK_EQ(fs_open(&r, &FS_USER, "/big", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/big", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_BUSY);
    CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
    CHECK(st.id.ino == before.id.ino && st.size == sizeof mb3);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_open(&other, &FS_USER, "/other", FS_O_READ), FS_OK);   // the table in use
    CHECK_EQ(fs_open(&w, &FS_USER, "/big", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/big", &st), FS_OK);
    CHECK(st.id.ino != before.id.ino);
    CHECK_EQ(fs_open(&w2, &FS_USER, "/big", FS_O_WRITE), FS_BUSY);
    CHECK_EQ(fs_open(&r, &FS_USER, "/big", FS_O_READ), FS_BUSY);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, "/big", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(run_background(), 3);
    // A log file's reader, revoked by the writer's emptying open.
    fs_file_t lf;
    CHECK_EQ(fs_open(&lf, &FS_SYSTEM, "/sys/log/big", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t put = 0;
    CHECK_EQ(fs_write(&lf, mb3, sizeof mb3, &put), FS_OK);
    CHECK_EQ(fs_close(&lf), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/sys/log/big", &before), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, "/sys/log/big", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, "/sys/log/big", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC),
             FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/sys/log/big", &st), FS_OK);
    CHECK(st.id.ino != before.id.ino);          // swapped, not cut in place
    CHECK_EQ(run_background(), 3);
    uint8_t b[16];
    size_t got = 0;
    CHECK_EQ(fs_read(&r, b, sizeof b, &got), FS_REVOKED);
    CHECK_EQ(got, 0);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_close(&other), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A file whose blocks reach one step or less is cut in place, and keeps its identity; so is one
// with another name (the swap would leave the other name on the old contents).
TEST(short_or_linked_truncating_open_cuts_in_place) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    CHECK_EQ(write_file("/short", mb3, FS_EXT4_STEP), FS_OK);
    CHECK_EQ(write_file("/a", mb3, sizeof mb3), FS_OK);
    CHECK_EQ(ext4_flink("/a", "/b"), EOK);
    const char *paths[] = { "/short", "/a" };
    for (size_t i = 0; i < 2; i++) {
        fs_stat_t before;
        CHECK_EQ(fs_stat(&FS_USER, paths[i], &before), FS_OK);
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_USER, paths[i], FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
        fs_id_t id;
        CHECK_EQ(fs_file_id(&f, &id), FS_OK);
        CHECK(id.ino == before.id.ino && id.gen == before.id.gen);
        CHECK_EQ(fs_size(&f), 0);
        CHECK_EQ(fs_close(&f), FS_OK);
    }
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/b", &st), FS_OK);
    CHECK_EQ(st.size, 0);                       // the other name sees the cut
    CHECK_EQ(run_background(), 0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// On a full card there is no room for the new inode: one step is cut in the call, which makes it.
TEST(full_card_truncates_a_step_in_the_call) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    fs_stat_t before;
    CHECK_EQ(fs_stat(&FS_USER, "/big", &before), FS_OK);
    fill_card();
    uint64_t free1 = free_now();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/big", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    fs_id_t id;
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK(id.ino != before.id.ino || id.gen != before.id.gen);
    CHECK_EQ(fs_size(&f), 0);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(free_now() >= free1 + FS_EXT4_STEP - 8192);
    CHECK_EQ(run_background(), 2);
    CHECK(free_now() >= free1 + sizeof mb3 - 8192);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// fs_truncate() keeps the file's identity, so a cut freeing more than one step is refused
// (FS_INVAL) and changes nothing; one step or less goes through.
TEST(long_cut_is_refused) {
    memset(mb3, 0x5A, sizeof mb3);
    setup();
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/big", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&f, sizeof mb3 - FS_EXT4_STEP - 4096), FS_OK);
    CHECK_EQ(fs_truncate(&f), FS_INVAL);
    CHECK_EQ(fs_size(&f), sizeof mb3);
    CHECK_EQ(fs_seek(&f, sizeof mb3 - FS_EXT4_STEP), FS_OK);
    CHECK_EQ(fs_truncate(&f), FS_OK);
    CHECK_EQ(fs_size(&f), sizeof mb3 - FS_EXT4_STEP);
    CHECK_EQ(fs_seek(&f, 0), FS_OK);
    CHECK_EQ(fs_truncate(&f), FS_INVAL);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Emptying a file as it opens goes through the journal. lwext4's open starts a transaction only
// for O_CREAT, which the backend gives only for a missing file; the truncation starts its own.
static unsigned started;

static int count_starts(void) {
    started++;
    return backend_hook();
}

TEST(truncating_open_is_journalled) {
    setup();
    fill_big();
    CHECK_EQ(write_file("/f", big, 200u << 10), FS_OK);
    backend_hook = ext4_trans_start_hook;
    ext4_trans_start_hook = count_starts;
    started = 0;
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK(started > 0);
    CHECK_EQ(fs_size(&f), 0);
    ext4_trans_start_hook = backend_hook;
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- damage ---------------------------------------------------------------------------------

// A directory whose size says it has a block more than it has: the hole is damage (SOS's check
// in lwext4), not a card that failed. Found by a call that writes (a removal looks inside it),
// the card goes read-only (decision 34); found by a listing, it is only reported.
TEST(damage_in_a_call_that_writes) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/a", "a", 1), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
    struct ext4_fs *fs = ext4_mount_fs("/");
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(fs, st.id.ino, &ref), EOK);
    ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_INDEX);
    ext4_inode_set_size(ref.inode, st.size + 4096);
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);

    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    fs_err_t err;
    while ((err = fs_readdir(&d, &st)) == FS_OK && st.name[0]) {
    }
    CHECK_EQ(err, FS_CORRUPT);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);    // a listing: reported only

    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_CORRUPT);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_DAMAGE);
    writes_refused();
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);       // reads go on
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);
    // The test wrote its damage to the card itself (outside a transaction), so e2fsck would
    // find it: the card mounts again, writable, and that is all.
    mount_or_die();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
}

// A directory whose ".." names the wrong directory: ".." in a path goes up by the path's text,
// which is what lwext4 reads, so the walk checks the directory the call will act on.
TEST(dotdot_by_the_path) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/a/b"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/c"), FS_OK);
    CHECK_EQ(write_file("/c/x", "x", 1), FS_OK);
    fs_stat_t b, c;
    CHECK_EQ(fs_stat(&FS_USER, "/a/b", &b), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/c", &c), FS_OK);
    struct ext4_fs *fs = ext4_mount_fs("/");
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(fs, b.id.ino, &ref), EOK);
    if (ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX)) {
        CHECK_EQ(ext4_dir_dx_reset_parent_inode(&ref, c.id.ino), EOK);
    } else {
        struct ext4_dir_search_result res;
        CHECK_EQ(ext4_dir_find_entry(&res, &ref, "..", 2), EOK);
        ext4_dir_en_set_inode(res.dentry, c.id.ino);
        ext4_dir_set_csum(&ref, (void *)res.block.data);
        ext4_bcache_set_dirty(res.block.buf);
        CHECK_EQ(ext4_dir_destroy_result(&ref, &res), EOK);
    }
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a/b/../x", &st), FS_NOENT);    // "/a/x", not "/c/x"
    CHECK_EQ(write_file("/a/b/../y", "y", 1), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/a/y", &st), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/c/y", &st), FS_NOENT);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
}

// A card that fails a read is FS_IO, not damage, and makes nothing read-only.
TEST(card_read_failure_is_io) {
    setup();
    fill_big();
    CHECK_EQ(write_file("/big", big, sizeof big), FS_OK);
    fs_unmount();
    mount_or_die();                                     // an empty cache
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/big", FS_O_READ), FS_OK);
    rd.bytes = 0;                                       // every read now out of range: EIO
    size_t n;
    fs_err_t err = fs_read(&r, big, sizeof big, &n);
    rd.bytes = IMAGE_BYTES;
    CHECK_EQ(err, FS_IO);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_close(&r), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- the reserve ----------------------------------------------------------------------------

// The most bytes one transaction took above what was held when it started (the cache filling
// included), over a workload through the layer: what the budget's reserve must cover.
static size_t trans_start, worst;
static bool in_trans;

static void trans_close(void) {
    if (!in_trans)
        return;
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    if (s.peak - trans_start > worst)
        worst = s.peak - trans_start;
    in_trans = false;
}

static int measuring_hook(void) {
    trans_close();
    int r = backend_hook();
    if (r == EOK) {
        ext4_cache_trim("/", true);                   // the hook's own state at a shortfall: a cold cache
        trans_start = held();
        ext4_mem_reset_peak();
        in_trans = true;
    }
    return r;
}

#define STEP(call) do { CHECK_EQ((call), FS_OK); trans_close(); } while (0)

static size_t measure_reserve(void) {
    setup();
    fill_big();
    backend_hook = ext4_trans_start_hook;
    ext4_trans_start_hook = measuring_hook;
    worst = 0;
    char path[64];
    STEP(fs_mkdir(&FS_USER, "/w"));
    // Directories four deep with a few files and a second owner in each, as the permissions
    // soak made them: a mkdir there dirtied eight blocks and 44 KB with a cold cache.
    strcpy(path, "/w");
    for (int i = 0; i < 6; i++) {
        snprintf(path + strlen(path), sizeof path - strlen(path), "/deep%d", i);
        STEP(fs_mkdir(&FS_ROOT, path));
        STEP(fs_set_owner(&FS_ROOT, path, 1001, 1001));
        STEP(fs_set_mode(&FS_ROOT, path, 0750));
    }
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof path, "/w/d%d", i);
        STEP(fs_mkdir(&FS_USER, path));
        for (int j = 0; j < 40; j++) {
            snprintf(path, sizeof path, "/w/d%d/file-with-a-longer-name-%03d", i, j);
            STEP(write_file(path, big, (size_t)(j * 977) % 9000));
        }
    }
    STEP(write_file("/w/one-call", big, sizeof big));           // 512 KB in one call
    fs_file_t f;
    STEP(fs_open(&f, &FS_USER, "/w/pieces", FS_O_WRITE | FS_O_CREATE));
    for (int i = 0; i < 128; i++) {
        size_t n;
        STEP(fs_write(&f, big + i * 4096, 4096, &n));
    }
    STEP(fs_seek(&f, 900000));
    STEP(fs_close(&f));
    STEP(fs_rename(&FS_USER, "/w/d0", "/w/d1/d0", 0));
    STEP(fs_rename(&FS_USER, "/w/one-call", "/w/d2/moved", 0));
    for (int j = 0; j < 40; j += 3) {
        snprintf(path, sizeof path, "/w/d3/file-with-a-longer-name-%03d", j);
        STEP(fs_remove(&FS_USER, path));
    }
    STEP(fs_open(&f, &FS_USER, "/w/pieces", FS_O_READ | FS_O_WRITE));
    STEP(fs_seek(&f, 1000));
    STEP(fs_truncate(&f));
    STEP(fs_close(&f));
    STEP(fs_remove(&FS_USER, "/w/d2/moved"));
    STEP(fs_set_mode(&FS_USER, "/w/d4", 0700));
    STEP(fs_set_times(&FS_USER, "/w/d4", fs_time_s(1600000000)));
    ext4_trans_start_hook = backend_hook;
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    return worst;
}

// The figure FS_EXT4_RESERVE holds, measured on this 64-bit host, where lwext4's structures
// are larger than on the board's 32-bit core: the board's own figure comes with the firmware
// build (#1271). The reserve stays above it.
TEST(reserve_covers_a_transaction) {
    size_t most = measure_reserve();
    printf("  the most one transaction took: %zu bytes (reserve %u)\n", most, FS_EXT4_RESERVE);
    CHECK(most > 0);
    CHECK(most <= FS_EXT4_RESERVE);
}

// Each kind of joining call by itself, in a full directory five deep: what its own reserve must
// cover (fs_ext4.h). One reserve for all of them was once more than a write needs and less than
// a mkdir does.
static char deep[128];
static fs_file_t kind_file, kind_other;

static fs_err_t kind_create(int i) {
    char p[200];
    fs_file_t f;
    snprintf(p, sizeof p, "%s/file-with-a-longer-name-%04d", deep, i);
    fs_err_t err = fs_open(&f, &FS_USER, p, FS_O_WRITE | FS_O_CREATE);
    return err == FS_OK ? fs_close(&f) : err;
}

static fs_err_t kind_mkdir(int i) {
    char p[200];
    snprintf(p, sizeof p, "%s/dir-with-a-longer-name-%04d", deep, i);
    return fs_mkdir(&FS_USER, p);
}

static fs_err_t kind_rename(int i) {
    char p[200], q[200];
    snprintf(p, sizeof p, "%s/file-with-a-longer-name-%04d", deep, i);
    snprintf(q, sizeof q, "/w/moved-to-another-%04d", i);
    return fs_rename(&FS_USER, p, q, 0);
}

static fs_err_t kind_inode(int i) {
    char p[200];
    snprintf(p, sizeof p, "%s/file-with-a-longer-name-%04d", deep, 200 + i);
    fs_err_t err = fs_set_mode(&FS_USER, p, 0600);
    return err == FS_OK ? fs_set_times(&FS_USER, p, fs_time_s(1600000000)) : err;
}

static fs_err_t kind_remove(int i) {
    char p[200];
    snprintf(p, sizeof p, "%s/file-with-a-longer-name-%04d", deep, 200 + i);
    return fs_remove(&FS_USER, p);
}

static fs_err_t kind_rmdir(int i) {
    char p[200];
    snprintf(p, sizeof p, "%s/dir-with-a-longer-name-%04d", deep, i);
    return fs_remove(&FS_USER, p);
}

// Two files written in turn: each block of one is an extent of its own.
static fs_err_t kind_write(int i) {
    size_t n;
    return fs_write(i & 1 ? &kind_file : &kind_other, big, 4096, &n);
}

// Written over in place, or on inside the last block: no block is allocated.
static fs_err_t kind_overwrite(int i) {
    size_t n;
    if (i & 1)
        return fs_write(&kind_file, big, 9, &n);
    fs_err_t err = fs_seek(&kind_other, (uint64_t)(i % 700) * 4096 + 5);
    return err != FS_OK ? err : fs_write(&kind_other, big, 6000, &n);
}

// Whether the heap could give `need`, as a call asks for it.
static bool heap_gives(size_t need) {
    bool ok = ext4_mem_hold(need);
    ext4_mem_hold_end();
    return ok;
}

// The heap left with the least that heap_gives(need) says yes to, in bytes and in runs of
// a block's length: found by asking it, a block and then a KB at a time.
static void heap_just_has(size_t need) {
    ext4_cache_trim("/", true);
    size_t left = 0;
    unsigned runs = 1;
    ramdisk_heap = 0;
    while (ramdisk_heap_runs = ramdisk_heap_bigs + runs, !heap_gives(need))
        runs++;
    while (ramdisk_heap = ramdisk_heap_used + left + 1, !heap_gives(need))
        left += 1024;
}

static void heap_has_all(void) {
    ramdisk_heap = ramdisk_heap_runs = 0;
}

// The budget each transaction starts with: what is held then, with the cache given back, and
// `kind_room` more, and the heap no more than its own check asks. The backend's own hook, which would refuse the start, is not asked.
static size_t kind_room;

static int kind_hook(void) {
    ext4_mem_set_budget(0);
    ext4_cache_trim("/", true);
    ext4_mem_set_budget(held() + kind_room);
    heap_just_has(kind_room);
    return EOK;
}

enum { KIND_FILES = 400 };

// `n` calls of one kind, each with only `reserve` to take: none may fail partway, which would
// leave the card read-only.
static void kind_fits(const char *name, fs_err_t (*op)(int), int n, size_t reserve) {
    kind_room = reserve;
    ext4_trans_start_hook = kind_hook;
    int done = 0;
    while (done < n && op(done) == FS_OK && fs_ext4_read_only() == FS_EXT4_WRITABLE)
        done++;
    ext4_trans_start_hook = backend_hook;
    ext4_mem_set_budget(0);
    heap_has_all();
    if (done < n)
        fprintf(stderr, "%s: call %d failed with %zu bytes of room\n", name, done, reserve);
    CHECK_EQ(done, n);
}

TEST(each_kind_of_call_fits_its_reserve) {
    setup();
    fill_big();
    backend_hook = ext4_trans_start_hook;
    CHECK_EQ(fs_mkdir(&FS_USER, "/w"), FS_OK);
    strcpy(deep, "/w");
    for (int i = 0; i < 5; i++) {
        snprintf(deep + strlen(deep), sizeof deep - strlen(deep), "/deep%d", i);
        CHECK_EQ(fs_mkdir(&FS_USER, deep), FS_OK);
    }
    CHECK_EQ(fs_open(&kind_file, &FS_USER, "/w/a", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&kind_other, &FS_USER, "/w/b", FS_O_WRITE | FS_O_CREATE), FS_OK);
    // What a write whose first block makes the file's tree grow asks for at its second start.
    kind_fits("write", kind_write, 1400, FS_EXT4_RESERVE_BLOCK + FS_EXT4_RESERVE_TREE +
              FS_EXT4_RESERVE_AGAIN);
    size_t few;
    CHECK_EQ(fs_write(&kind_file, big, 9, &few), FS_OK);        // into a new block
    kind_fits("overwrite", kind_overwrite, 400, FS_EXT4_RESERVE_WRITE);
    CHECK_EQ(fs_close(&kind_file), FS_OK);
    CHECK_EQ(fs_close(&kind_other), FS_OK);
    kind_fits("mkdir", kind_mkdir, 200, FS_EXT4_RESERVE_JOIN);
    kind_fits("create", kind_create, KIND_FILES, FS_EXT4_RESERVE_JOIN);
    kind_fits("rename", kind_rename, 200, FS_EXT4_RESERVE_JOIN);
    kind_fits("inode", kind_inode, 200, FS_EXT4_RESERVE_INODE);
    kind_fits("remove", kind_remove, 200, FS_EXT4_RESERVE_JOIN);
    kind_fits("rmdir", kind_rmdir, 200, FS_EXT4_RESERVE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- the volume -----------------------------------------------------------------------------

// The mount takes the block for the cache's records, the unmount gives it back; so does a mount
// that fails after it was taken.
TEST(the_records_block_lives_with_the_mount) {
    setup();
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    CHECK_EQ(m.record_slots, 8);
    CHECK(m.records > 0);
    fs_unmount();
    ext4_mem_stats(&m);
    CHECK_EQ(m.record_slots, 0);
    CHECK_EQ(m.records, 0);
    // A budget with room for fewer blocks than the threshold: no more slots than that.
    ext4_mem_set_budget(6 * 4096);
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    ext4_mem_stats(&m);
    CHECK_EQ(m.record_slots, 6);
    fs_unmount();
    ext4_mem_set_budget(0);
    ramdisk_alloc_fail_at = ramdisk_allocs + 2;     // the first after the records' block
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_FAILED);
    CHECK_EQ(why.code, ENOMEM);
    ramdisk_alloc_fail_at = 0;
    ext4_mem_stats(&m);
    CHECK_EQ(m.record_slots, 0);
    CHECK_EQ(m.now, 0);
    ext4_mem_set_budget(0);
}

TEST(volume_calls) {
    setup();
    fs_volume_t v;
    fs_why_t why = { 0 };
    CHECK_EQ(fs_volume(&v, FS_VOLUME_FREE, &why), FS_OK);
    CHECK(!strcmp(v.kind, "ext4"));
    CHECK_EQ(v.unit, 4096);
    CHECK(v.total > 0 && v.total <= IMAGE_BYTES);
    CHECK(v.free_bytes > 0 && v.free_bytes < v.total);
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(total, v.total);
    CHECK_EQ(free_bytes, v.free_bytes);
    fill_big();
    CHECK_EQ(write_file("/f", big, 40960), FS_OK);
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK(free_bytes <= v.free_bytes - 40960);
    CHECK(!strcmp(fs_format_kind(), "ext4"));

    // A mount: a new card id each time; the files are there. Unmounted, the calls that take a
    // path or ask for space say there is no card, and a handle opened before is stale.
    fs_card_t before = fs_card_id();
    fs_file_t held;
    CHECK_EQ(fs_open(&held, &FS_USER, "/f", FS_O_READ), FS_OK);
    fs_unmount();
    CHECK_EQ(fs_card_id(), 0);
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    CHECK(why.words != NULL);
    {
        fs_stat_t st;
        fs_file_t f;
        fs_dir_t d;
        char buf[4];
        size_t n = 99;
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_NOCARD);
        CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);
        CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_NOCARD);
        CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_NOCARD);
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOCARD);
        CHECK_EQ(fs_space(&total, &free_bytes), FS_NOCARD);
        CHECK_EQ(fs_read(&held, buf, sizeof buf, &n), FS_STALE);   // its card is gone
        CHECK_EQ(n, 0);
    }
    const char *kind = "", *refusal = "x";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK(!strcmp(kind, "ext4"));
    CHECK(!strcmp(refusal, ""));
    CHECK(fs_card_id() != 0 && fs_card_id() != before);
    CHECK(exists("/f"));
    CHECK_EQ(fs_close(&held), FS_STALE);        // another card id: the old handle is gone
    CHECK(!exists("/d"));

    // A format empties it, and leaves it unmounted; it dates the root by the clock, whether or
    // not a mount came first.
    fs_unmount();
    ext4_time_hook = NULL;
    clock_now = 1700000500;
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    clock_now = 1700000000;
    CHECK_EQ(fs_card_id(), 0);
    mount_or_die();
    CHECK(!exists("/f"));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000500);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// What isn't ext4, and ext4 of another shape, don't mount; nothing is left registered.
TEST(volume_refusals) {
    setup();
    fs_unmount();
    memset(rd.image, 0, IMAGE_BYTES);
    fs_why_t why = { 0 };
    const char *kind = "x", *refusal = "x";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_FAILED);
    CHECK(why.words != NULL);
    CHECK(!strcmp(kind, ""));
    CHECK_EQ(fs_card_id(), 0);

    // 1 KB blocks: a shape this board's `sd format` doesn't make.
    fs_ext4_device_t small = device(&ext4_format_small);
    fs_ext4_attach(&small);
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_REFUSED);
    CHECK(refusal[0] != 0);
    printf("  refused: %s\n", refusal);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);

    // No device: the no-card words.
    fs_ext4_attach(NULL);
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_FAILED);
    CHECK(!strcmp(why.words, "card not ready"));
    fs_ext4_attach(&d);
}


// --- listings in hash order (the user's choice, 2026-12-15) ----------------------------------

// Whether `name` is in names[0..n).
static bool among(char (*names)[48], int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcmp(names[i], name))
            return true;
    return false;
}

// A listing open while files are made in its directory gives every entry that was there when it
// began once: the creations split the index's leaves, moving entries to later blocks, which a
// listing by offset met again. New entries may or may not appear, but once at most. The same
// with the listing stopped and resumed by its place (fs_dir_tell(), fs_dir_seek(): Lua's pages).
TEST(listing_while_creating_gives_each_once) {
    static char seen[3000][48];
    for (int by_place = 0; by_place <= 1; by_place++) {
        setup();
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
        char path[64];
        int made = 0;
        for (; made < 300; made++) {
            snprintf(path, sizeof path, "/d/a-mail-like-file-name-%05d.eml", made);
            CHECK_EQ(write_file(path, "x", 1), FS_OK);
        }
        fs_dir_t d;
        fs_stat_t st;
        CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
        int n = 0, repeats = 0;
        for (;;) {
            CHECK_EQ(fs_readdir(&d, &st), FS_OK);
            if (!st.name[0])
                break;
            repeats += among(seen, n, st.name);
            if (n < 3000)
                snprintf(seen[n++], 48, "%.47s", st.name);
            uint64_t place = fs_dir_tell(&d);
            if (by_place)
                CHECK_EQ(fs_closedir(&d), FS_OK);
            for (int k = 0; k < 2 && made < 1500; k++, made++) {
                snprintf(path, sizeof path, "/d/a-mail-like-file-name-%05d.eml", made);
                CHECK_EQ(write_file(path, "x", 1), FS_OK);
            }
            if (by_place) {
                CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
                CHECK_EQ(fs_dir_seek(&d, place), FS_OK);
            }
        }
        CHECK_EQ(fs_closedir(&d), FS_OK);
        CHECK_EQ(repeats, 0);
        for (int i = 0; i < 300; i++) {
            snprintf(path, sizeof path, "a-mail-like-file-name-%05d.eml", i);
            CHECK(among(seen, n, path));
        }
        CHECK(made == 1500);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// The names' hash cut to few values, so that names which share one fill more than a leaf and go on
// in the next (an index entry's low bit): with the real hash that takes two of billions.
static uint32_t weak_hash;             // the major hash's bits kept, or 0 for the real one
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

// A directory's entries with their keys, read by offset: what ext4_dir_entry_after() has to give is
// worked out from them, without the index and without what it remembers of a leaf. "." and ".."
// are left out: an indexed directory keeps them outside its leaves, and a listing drops them.
typedef struct {
    int n;
    struct { uint64_t hash; uint32_t ino; char name[16]; } e[2000];
} by_hand_t;

static void read_by_hand(by_hand_t *h, uint32_t dir) {
    struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
    int version = ext4_get8(sb, default_hash_version);
    if (version <= EXT2_HTREE_TEA && ext4_sb_check_flag(sb, EXT4_SUPERBLOCK_FLAGS_UNSIGNED_HASH))
        version += 3;
    uint64_t off = 0;
    uint32_t ino, major, minor;
    uint8_t type;
    char name[256];
    h->n = 0;
    while (ext4_dir_entry_at("/", dir, &off, &ino, &type, name) == EOK && h->n < 2000) {
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        CHECK_EQ(ext2_htree_hash(name, (int)strlen(name), (const void *)sb->hash_seed, version,
                                 &major, &minor), EOK);
        h->e[h->n].hash = (uint64_t)major << 32 | minor;
        h->e[h->n].ino = ino;
        snprintf(h->e[h->n++].name, sizeof h->e[0].name, "%.15s", name);
    }
}

// The entry after a key, by going through them all; -1 past the last.
static int after_by_hand(const by_hand_t *h, bool first, uint32_t major, uint32_t minor,
                         uint32_t ino) {
    uint64_t from = (uint64_t)major << 32 | minor;
    int best = -1;
    for (int i = 0; i < h->n; i++) {
        if (!first && (h->e[i].hash < from || (h->e[i].hash == from && h->e[i].ino <= ino)))
            continue;
        if (best < 0 || h->e[i].hash < h->e[best].hash ||
            (h->e[i].hash == h->e[best].hash && h->e[i].ino < h->e[best].ino))
            best = i;
    }
    return best;
}

// What is remembered of a leaf (#1335) never shows: four listings of two directories take turns
// at random with files made, removed and renamed there, a directory removed and made again (its
// inode and blocks used anew), and a mount, and every step gives what a walk by hand does. The
// names are short, so that a leaf has more entries than are remembered.
static void steps_match_by_hand(void) {
    setup();
    static const char *const dirs[2] = {"/d", "/e"};
    struct { int d; bool first; uint32_t major, minor, ino; } c[4] = {{0}};
    uint32_t ino[2];
    fs_stat_t st;
    char path[64], to[64], name[256];
    static by_hand_t hand[2];
    bool changed[2] = {true, true};
    for (int d = 0; d < 2; d++) {
        CHECK_EQ(fs_mkdir(&FS_USER, dirs[d]), FS_OK);
        for (int i = 0; i < (d ? 40 : 500); i++) {
            snprintf(path, sizeof path, "%s/f%d", dirs[d], i);
            CHECK_EQ(write_file(path, "", 0), FS_OK);
        }
        CHECK_EQ(fs_stat(&FS_USER, dirs[d], &st), FS_OK);
        ino[d] = st.id.ino;
    }
    for (int i = 0; i < 4; i++) {
        c[i].d = i == 3;
        c[i].first = true;
    }
    uint32_t rng = 12345;
    unsigned wrong = 0, ends = 0, k = 0;
    for (int step = 0; step < 1200; step++) {
        rng = rng * 1664525u + 1013904223u;
        unsigned op = (rng >> 8) % 100;
        if ((rng >> 16) % 32 < 4)                       // the same listing for a while
            k = (rng >> 16) % 32;
        int d = (int)((rng >> 20) % 2);
        unsigned f = (rng >> 21) % 650;
        snprintf(path, sizeof path, "%s/f%u", dirs[d], f);
        // Half the changes are to the entry the listing would give next.
        int next = -1;
        if (op < 12 && (rng >> 6) % 2 && !changed[c[k].d]) {
            d = c[k].d;
            next = after_by_hand(&hand[d], c[k].first, c[k].major, c[k].minor, c[k].ino);
            if (next >= 0)
                snprintf(path, sizeof path, "%s/%s", dirs[d], hand[d].e[next].name);
        }
        if (op < 12)
            changed[d] = true;
        else if (op < 16)
            changed[0] = changed[1] = true;
        if (op < 6 && next < 0) {
            CHECK_EQ(write_file(path, "", 0), FS_OK);
        } else if (op < 12) {
            fs_err_t err = fs_remove(&FS_USER, path);
            CHECK(err == FS_OK || err == FS_NOENT);
        } else if (op < 14) {
            snprintf(to, sizeof to, "%s/g%u", dirs[!d], f);
            fs_err_t err = fs_rename(&FS_USER, path, to, 0);
            CHECK(err == FS_OK || err == FS_NOENT || err == FS_EXIST);
        } else if (op == 14 && step % 7 == 0) {         // /e emptied, removed and made again
            fs_dir_t h;
            for (;;) {
                CHECK_EQ(fs_opendir(&h, &FS_USER, "/e"), FS_OK);
                CHECK_EQ(fs_readdir(&h, &st), FS_OK);
                CHECK_EQ(fs_closedir(&h), FS_OK);
                if (!st.name[0])
                    break;
                snprintf(path, sizeof path, "/e/%.40s", st.name);
                CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
            }
            CHECK_EQ(write_file("/taker", "", 0), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
            CHECK_EQ(write_file("/taker", "x", 1), FS_OK);   // the old directory's block, maybe
            CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
            CHECK_EQ(write_file("/e/new", "", 0), FS_OK);
            CHECK_EQ(fs_stat(&FS_USER, "/e", &st), FS_OK);
            ino[1] = st.id.ino;
            c[3].first = true;
        } else if (op == 15 && step % 2 == 0) {
            fs_unmount();
            mount_or_die();
        } else {
            int e = c[k].d;
            uint8_t type;
            if (changed[e])
                read_by_hand(&hand[e], ino[e]);
            changed[e] = false;
            int i = after_by_hand(&hand[e], c[k].first, c[k].major, c[k].minor, c[k].ino);
            bool there = i >= 0;
            int got;
            bool from_start = c[k].first;
            do {
                got = ext4_dir_entry_after("/", ino[e], from_start, &c[k].major, &c[k].minor,
                                           &c[k].ino, &type, name);
                from_start = false;
            } while (got == EOK && (!strcmp(name, ".") || !strcmp(name, "..")));
            if (got != (there ? EOK : ENOENT) ||
                (there && (strcmp(name, hand[e].e[i].name) || c[k].ino != hand[e].e[i].ino ||
                           ((uint64_t)c[k].major << 32 | c[k].minor) != hand[e].e[i].hash)))
                if (!wrong++)
                    printf("  step %d: %s, got %s (%d)\n", step, there ? hand[e].e[i].name : "the end",
                           got == EOK ? name : "nothing", got);
            c[k].first = !there;                        // from the start again after the end
            ends += !there;
        }
    }
    CHECK_EQ(wrong, 0);
    CHECK(ends > 2);
    fs_unmount();
    if (!weak_hash)                                     // e2fsck knows only the real one
        CHECK_EQ(fsck(), 0);
}

TEST(listing_steps_match_a_walk_by_hand) {
    steps_match_by_hand();
}

TEST(listing_steps_match_when_hashes_collide) {
    weak_hash = 0x80000000u;
    steps_match_by_hand();
    weak_hash = 0;
}

static int names_in(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    int n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, dir), FS_OK);
    while (fs_readdir_name(&d, &st) == FS_OK && st.name[0])
        n++;
    CHECK_EQ(fs_closedir(&d), FS_OK);
    return n;
}

// Leaves that begin with the hash the one before ended with, many of them.
TEST(listing_across_leaves_that_share_a_hash) {
    static const uint32_t kept[] = {0xF0000000u, 0xFC000000u, 0xFF000000u};
    char path[64];
    for (int k = 0; k < 3; k++) {
        setup();
        weak_hash = kept[k];
        CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
        for (int i = 0; i < 1500; i++) {
            snprintf(path, sizeof path, "/d/f%d", i);
            CHECK_EQ(write_file(path, "", 0), FS_OK);
        }
        CHECK_EQ(names_in("/d"), 1500);
        fs_unmount();
        weak_hash = 0;
    }
}

// A directory without an index, as mke2fs leaves a card's root: it grows by a block without its
// first one changing, on a volume without indexes, and a listing just made remembers that one; on
// another it gets an index then, and the names are in other blocks.
static void a_plain_directory_grows(bool gets_index) {
    setup();
    struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
    uint32_t features = sb->features_compatible;
    sb->features_compatible = features & ~(uint32_t)EXT4_FCOM_DIR_INDEX;
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    if (gets_index)
        sb->features_compatible = features;
    char path[128];
    int wrong = 0;
    for (int i = 0; i < 120; i++) {
        snprintf(path, sizeof path, "/d/%0100d", i);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
        wrong += names_in("/d") != i + 1;
    }
    CHECK_EQ(wrong, 0);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    CHECK_EQ(ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX), gets_index);
    CHECK(ext4_inode_get_size(sb, ref.inode) > 4096);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    sb->features_compatible = features;
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);  // writes the superblock, with all its features
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}
TEST(listing_of_a_growing_directory_without_an_index) {
    a_plain_directory_grows(false);
    a_plain_directory_grows(true);
}

// Files made in a leaf that was empty when the listing before passed it over: every file but
// those of the last hashes is removed, the rest listed, and the removed ones made again one by one.
TEST(listing_after_an_empty_leaf_is_used_again) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    char path[128];
    for (int i = 0; i < 60; i++) {
        snprintf(path, sizeof path, "/d/%0100d", i);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
    }
    struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
    int version = ext4_get8(sb, default_hash_version);
    if (version <= EXT2_HTREE_TEA && ext4_sb_check_flag(sb, EXT4_SUPERBLOCK_FLAGS_UNSIGNED_HASH))
        version += 3;
    bool gone[60];
    int left = 0;
    for (int i = 0; i < 60; i++) {
        uint32_t major, minor;
        snprintf(path, sizeof path, "/d/%0100d", i);
        CHECK_EQ(ext2_htree_hash(path + 3, 100, (const void *)sb->hash_seed, version, &major,
                                 &minor), EOK);
        gone[i] = major < 0xC0000000u;          // the first leaves' hashes
        if (gone[i])
            CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
        left += !gone[i];
    }
    CHECK(left > 0 && left < 60);
    CHECK_EQ(names_in("/d"), left);
    for (int i = 0; i < 60; i++) {
        if (!gone[i])
            continue;
        snprintf(path, sizeof path, "/d/%0100d", i);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
        CHECK_EQ(names_in("/d"), ++left);
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A directory of several leaves emptied, listed, removed and made again on the same inode: the
// removal frees its blocks without writing them.
TEST(listing_of_a_directory_made_again) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    char path[64];
    fs_stat_t st, again;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 500; i++) {
            snprintf(path, sizeof path, "/e/f%d", i);
            CHECK_EQ(pass ? fs_remove(&FS_USER, path) : write_file(path, "", 0), FS_OK);
        }
    CHECK_EQ(names_in("/e"), 0);
    CHECK_EQ(fs_stat(&FS_USER, "/e", &st), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(write_file("/e/new", "", 0), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/e", &again), FS_OK);
    CHECK_EQ(again.id.ino, st.id.ino);          // or this tests nothing
    CHECK_EQ(names_in("/e"), 1);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// How many names a listing from a kept place gives.
static int names_from(const char *path, uint64_t place) {
    fs_dir_t d;
    fs_stat_t st;
    int n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, path), FS_OK);
    CHECK_EQ(fs_dir_seek(&d, place), FS_OK);
    while (fs_readdir_name(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static uint64_t dir_bytes(const char *path, uint32_t *ino) {
    fs_stat_t st;
    struct ext4_inode_ref ref;
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    uint64_t size = ext4_inode_get_size(&ext4_mount_fs("/")->sb, ref.inode);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    *ino = st.id.ino;
    return size;
}

// The same, the new directory grown to the old one's size before it is listed, from a place in the
// last leaf: only the inode's generation tells the two apart.
TEST(listing_of_a_directory_made_again_as_large) {
    static const uint8_t blocks[64 * 4096];
    static by_hand_t hand;
    const uint64_t place = 0xF000000000000000u;
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    char path[64];
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 500; i++) {
            snprintf(path, sizeof path, "/e/f%d", i);
            CHECK_EQ(pass ? fs_remove(&FS_USER, path) : write_file(path, "", 0), FS_OK);
        }
    uint32_t was, ino;
    uint64_t size = dir_bytes("/e", &was);
    CHECK_EQ(names_from("/e", place), 0);
    CHECK_EQ(write_file("/taker", "", 0), FS_OK);       // takes the freed blocks, not the inode
    CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(write_file("/taker", blocks, sizeof blocks), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    int n = 0;
    while (dir_bytes("/e", &ino) < size && n < 1000) {
        snprintf(path, sizeof path, "/e/g%d", n++);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
    }
    CHECK(ino == was && dir_bytes("/e", &ino) == size);         // or this tests nothing
    read_by_hand(&hand, ino);
    int want = 0;
    for (int i = 0; i < hand.n; i++)
        want += hand.e[i].hash >= place;
    CHECK(want > 0);
    CHECK_EQ(names_from("/e", place), want);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Another card, its directory on the same inode and block with other files.
TEST(listing_after_the_card_was_changed) {
    static uint8_t other[IMAGE_BYTES];
    fs_stat_t a, b;
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/one", "", 0), FS_OK);
    CHECK_EQ(write_file("/d/two", "", 0), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d", &a), FS_OK);
    fs_unmount();
    memcpy(other, rd.image, IMAGE_BYTES);
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/one", "", 0), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d", &b), FS_OK);
    CHECK(a.id.ino == b.id.ino && a.id.gen == b.id.gen);        // or this tests nothing
    CHECK_EQ(names_in("/d"), 1);
    fs_unmount();
    memcpy(rd.image, other, IMAGE_BYTES);
    mount_or_die();
    CHECK_EQ(names_in("/d"), 2);
    fs_unmount();
}

// fs_readdir_name(): the same names and kinds in the same order, nothing else filled in, and no
// inode read: a listing past the cache takes the directory's blocks and little more.
TEST(names_only_listing_reads_no_inodes) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/sub"), FS_OK);
    char path[80];
    for (int i = 0; i < 1500; i++) {
        snprintf(path, sizeof path, "/d/a-name-of-forty-five-characters-or-so-%05d", i);
        CHECK_EQ(write_file(path, "x", 1), FS_OK);
    }
    fs_dir_t a, b;
    fs_stat_t sa, sb;
    CHECK_EQ(fs_opendir(&a, &FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_opendir(&b, &FS_USER, "/d"), FS_OK);
    int n = 0, dirs = 0;
    for (;; n++) {
        CHECK_EQ(fs_readdir(&a, &sa), FS_OK);
        CHECK_EQ(fs_readdir_name(&b, &sb), FS_OK);
        CHECK(!strcmp(sa.name, sb.name));
        if (!sb.name[0])
            break;
        CHECK_EQ(sa.kind, sb.kind);
        CHECK(!sb.id.ino && !sb.size && !sb.mtime.sec && !sb.mode);
        dirs += sb.kind == FS_KIND_DIR;
    }
    CHECK_EQ(n, 1501);
    CHECK_EQ(dirs, 1);
    fs_closedir(&a);
    fs_closedir(&b);
    uint64_t reads[2];
    for (int names = 0; names < 2; names++) {
        fs_unmount();
        mount_or_die();
        CHECK_EQ(fs_opendir(&a, &FS_USER, "/d"), FS_OK);
        reads[names] = rd.reads;
        do
            CHECK_EQ(names ? fs_readdir_name(&a, &sa) : fs_readdir(&a, &sa), FS_OK);
        while (sa.name[0]);
        reads[names] = rd.reads - reads[names];
        fs_closedir(&a);
    }
    printf("  1501 entries: %u card reads, %u for the names\n", (unsigned)reads[0],
           (unsigned)reads[1]);
    CHECK(reads[1] < 60);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The end stays the end: an entry made after it isn't given by the same handle, unless it seeks.
// A seek to 0 starts again; one to a place goes on after the entry it was taken at.
TEST(listing_end_and_places) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/a", "x", 1), FS_OK);
    CHECK_EQ(write_file("/d/b", "x", 1), FS_OK);
    fs_dir_t d;
    fs_stat_t st;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_dir_tell(&d), 0);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    char first[8];
    snprintf(first, sizeof first, "%.7s", st.name);
    uint64_t after_first = fs_dir_tell(&d);
    CHECK(after_first != 0);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK(st.name[0] && strcmp(st.name, first));
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK_EQ(st.name[0], 0);
    CHECK_EQ(write_file("/d/c", "x", 1), FS_OK);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK_EQ(st.name[0], 0);                    // still the end
    CHECK_EQ(fs_dir_seek(&d, 0), FS_OK);
    int n = 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    CHECK_EQ(n, 3);
    CHECK_EQ(fs_dir_seek(&d, after_first), FS_OK);
    n = 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        CHECK(strcmp(st.name, first));
        n++;
    }
    CHECK_EQ(n, 2);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// `sd format`'s partition table (ext4_part_table(), ext4.md §5.6): one partition from 4 MB to
// the card's end, which the glue's reading (ext4_part_find()) finds; ext4 formatted inside it
// passes the shape check for its size and e2fsck. A card too small or too large has no table,
// and a sector 0 without one is the whole volume.
TEST(partition_table) {
    uint8_t mbr[512];
    uint64_t start = 0, count = 0;
    const uint64_t volume = 80u * 2048u;                    // an 80 MB card
    CHECK(ext4_part_table(mbr, volume, 0x12345678, &start, &count));
    CHECK_EQ(start, (uint64_t)EXT4_PART_START);
    CHECK_EQ(count, volume - EXT4_PART_START);
    CHECK_EQ(start % 8192, 0);                              // 4 MB aligned
    CHECK_EQ(mbr[446 + 4], 0x83);
    CHECK_EQ(mbr[510], 0x55);
    CHECK_EQ(mbr[511], 0xAA);
    CHECK_EQ((uint32_t)mbr[440] | (uint32_t)mbr[441] << 8 | (uint32_t)mbr[442] << 16 |
                 (uint32_t)mbr[443] << 24, 0x12345678u);
    for (int i = 1; i < 4; i++)                             // one entry only
        CHECK_EQ(mbr[446 + 16 * i + 4], 0);
    uint64_t s2, c2;
    ext4_part_find(mbr, volume, &s2, &c2);
    CHECK_EQ(s2, start);
    CHECK_EQ(c2, count);

    uint8_t untouched[512];
    memset(untouched, 0xA5, sizeof untouched);
    memcpy(mbr, untouched, sizeof mbr);
    CHECK(!ext4_part_table(mbr, EXT4_PART_START + EXT4_PART_MIN - 1, 1, &start, &count));
    CHECK(!ext4_part_table(mbr, (uint64_t)UINT32_MAX + 1, 1, &start, &count));
    CHECK_MEM(mbr, untouched, sizeof mbr);
    CHECK(ext4_part_table(mbr, EXT4_PART_START + EXT4_PART_MIN, 1, &start, &count));
    CHECK_EQ(count, (uint64_t)EXT4_PART_MIN);

    memset(mbr, 0, sizeof mbr);                             // no table: the whole volume
    ext4_part_find(mbr, volume, &s2, &c2);
    CHECK_EQ(s2, 0);
    CHECK_EQ(c2, volume);
    CHECK(ext4_part_table(mbr, volume, 1, &start, &count));
    mbr[446 + 12] = 0xFF;                                   // past the volume: the whole volume
    mbr[446 + 13] = 0xFF;
    mbr[446 + 14] = 0xFF;
    ext4_part_find(mbr, volume, &s2, &c2);
    CHECK_EQ(s2, 0);
    CHECK_EQ(c2, volume);

    // ext4 inside the partition, through a device over the whole card with the partition's
    // offset, as the glue's covers it: the format must stay inside the partition.
    fs_unmount();
    uint8_t *card = calloc(volume, 512);
    CHECK(card != NULL);
    if (!card)
        return;
    CHECK(ext4_part_table(card, volume, 1, &start, &count));
    static ramdisk_t whole, part;
    ramdisk_wrap(&whole, card, volume * 512);
    whole.bd.part_offset = start * 512;
    whole.bd.part_size = count * 512;
    ramdisk_wrap(&part, card + start * 512, count * 512);   // the partition's bytes, to read
    fs_ext4_device_t d = {
        .bd = &whole.bd,
        .params = &ext4_format_default,
        .bytes = count * 512,
        .read = ramdisk_shape_read,
        .read_ctx = &part,
        .now = now,
    };
    ext4_mem_set_budget(0);
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    const char *kind = "", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK(!strcmp(kind, "ext4"));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    fs_unmount();
    char out[512];
    ext4_shape_want_t want = ext4_format_want(&ext4_format_default, count * 512);
    CHECK_EQ(ext4_shape_check(&want, ramdisk_shape_read, &part, out, sizeof out), EXT4_SHAPE_OK);
    uint8_t again[512];                                     // the table as written: nothing
    CHECK(ext4_part_table(again, volume, 1, &s2, &c2));     // before the partition was touched
    CHECK_MEM(card, again, 512);
    for (uint64_t i = 1; i < start; i++)                    // the gap before it is still zero
        CHECK_EQ(card[i * 512] | card[i * 512 + 511], 0);
    if (ramdisk_have_e2fsck()) {
        char fsck_out[4096];
        int status = ramdisk_e2fsck(&part, fsck_out, sizeof fsck_out);
        if (status != 0)
            fprintf(stderr, "e2fsck -fn says %d:\n%s\n", status, fsck_out);
        CHECK_EQ(status, 0);
    }
    fs_ext4_attach(NULL);
    free(card);
}

// What the mount found (`sd check`, design §7). A clean card is neither replayed nor flagged. A
// card as a reset leaves it with nothing written since the mount (copied while mounted, idle)
// has the needs-recovery flag and the log's start set, but no transaction: not "replayed". A
// write cut at each of its card writes leaves, at some cuts, committed transactions the mount
// replays, and then the file is whole. The error bit a computer's check set is
// reported and kept, by a mount and by a clean unmount; with a journal the clean bit stays set
// while mounted, as Linux keeps it.
TEST(mount_info_says_what_the_mount_found) {
    setup();
    fs_ext4_mount_info_t mi = fs_ext4_mount_info();
    CHECK(!mi.recovered);
    CHECK(!mi.error_flag);
    uint8_t *cut = malloc(IMAGE_BYTES);
    CHECK(cut != NULL);
    if (!cut)
        return;

    fs_unmount();                                           // a clean stop, and a mount with
    mount_or_die();                                         // nothing to make (/.removing is)
    memcpy(cut, rd.image, IMAGE_BYTES);                     // then an idle reset
    fs_unmount();
    memcpy(rd.image, cut, IMAGE_BYTES);
    mount_or_die();
    mi = fs_ext4_mount_info();
    CHECK(!mi.recovered);
    CHECK(!mi.error_flag);

    // A write cut at each of its card writes in turn, as a power cut would: some cuts leave a
    // committed log the next mount replays, and then the file is there whole.
    static const char data[] = "kept";
    memcpy(cut, rd.image, IMAGE_BYTES);                     // the card before the write
    uint64_t w0 = rd.writes;
    CHECK_EQ(write_file("/a", data, sizeof data), FS_OK);
    uint64_t writes = rd.writes - w0;
    unsigned replays = 0;
    bool last_whole = false;                                // the last cut that replayed
    for (uint64_t k = 1; k <= writes; k++) {
        fs_unmount();
        memcpy(rd.image, cut, IMAGE_BYTES);
        mount_or_die();
        rd.fail_write_from = rd.writes + k;
        rd.fail_write_count = 1000000;
        (void)write_file("/a", data, sizeof data);
        fs_unmount();                                       // read-only: writes nothing more
        rd.fail_write_from = rd.fail_write_count = 0;
        mount_or_die();
        mi = fs_ext4_mount_info();
        CHECK(!mi.error_flag);
        if (mi.recovered) {
            replays++;
            last_whole = false;
            fs_stat_t st;
            if (fs_stat(&FS_USER, "/a", &st) == FS_OK && st.size == sizeof data) {
                fs_file_t f;
                char back[sizeof data] = { 0 };
                size_t n = 0;
                CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_OK);
                CHECK_EQ(fs_read(&f, back, sizeof back, &n), FS_OK);
                fs_close(&f);
                CHECK_MEM(back, data, sizeof data);
                last_whole = n == sizeof data;
            }
        }
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    printf("  %u of %llu cuts replayed a log\n", replays, (unsigned long long)writes);
    CHECK(replays > 0);
    CHECK(last_whole);                                      // its commit was the write's last
    mount_or_die();
    fs_unmount();
    CHECK_EQ(rd.image[1024 + 0x3A] & 0x03, 0x01);           // clean, no error
    CHECK_EQ(fsck(), 0);

    rd.image[1024 + 0x3A] |= 0x02;                          // a computer's check found errors
    mount_or_die();
    mi = fs_ext4_mount_info();
    CHECK(!mi.recovered);
    CHECK(mi.error_flag);
    CHECK_EQ(rd.image[1024 + 0x3A] & 0x03, 0x03);           // mounted: error kept, clean bit too
    fs_unmount();
    CHECK_EQ(rd.image[1024 + 0x3A] & 0x03, 0x03);
    free(cut);
}

// A new format over an old volume, and a reset between two of its first transactions. lwext4
// moves the journal's start past each transaction once it is written in place, and
// ext4_mkfs() leaves the journal's blocks as they were. Numbered from 1 at every format, the
// same calls on the new volume wrote the same journal blocks with the same numbers, and after a
// reset the replay ran on into the old volume's later transactions and wrote them back (dev-3: a
// reset during `sd format`'s layout gave back the previous format's /var). The numbers now
// start from the UUID, random at each format.
static uint32_t random_state = 12345;

static void counter_random(void *buf, size_t n) {
    uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        random_state = random_state * 1103515245u + 12345u;
        p[i] = (uint8_t)(random_state >> 16);
    }
}

TEST(a_new_format_forgets_the_old_journal) {
    static const char *const dirs[] = {
        "/sys", "/sys/log", "/sys/man", "/sys/tz", "/sys/tmp", "/var", "/var/conf",
        "/var/conf/tls", "/var/conf/mail", "/var/conf/tmp", "/var/mail",
    };
    const unsigned all = sizeof dirs / sizeof dirs[0], before = 6;
    setup();
    fs_unmount();
    fs_ext4_device_t d = device(test_params);
    d.random = counter_random;
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_why_t why = { 0 };
    int64_t old_time = clock_now;
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);              // the old volume
    mount_or_die();
    for (unsigned i = 0; i < all; i++)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, dirs[i]), FS_OK);
    fs_unmount();
    clock_now += 600;
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);              // the new one, over it
    mount_or_die();
    for (unsigned i = 0; i < before; i++)                   // the same calls, up to the reset
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, dirs[i]), FS_OK);
    uint8_t *cut = malloc(IMAGE_BYTES);
    CHECK(cut != NULL);
    if (!cut) {
        clock_now -= 600;
        fs_ext4_attach(NULL);
        return;
    }
    memcpy(cut, rd.image, IMAGE_BYTES);                     // the card at the reset
    fs_unmount();
    memcpy(rd.image, cut, IMAGE_BYTES);
    free(cut);
    mount_or_die();
    for (unsigned i = 0; i < all; i++) {
        fs_stat_t st;
        fs_err_t r = fs_stat(&FS_USER, dirs[i], &st);
        if (i < before) {
            CHECK_EQ(r, FS_OK);
            CHECK(st.mtime.sec != old_time);                    // the new volume's
        } else {
            CHECK(r == FS_NOENT || r == FS_NOPATH);         // not the old volume's, back
        }
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    clock_now -= 600;
    fs_ext4_attach(NULL);
}

// --- write grouping (design §16; decisions 35 to 46) -----------------------------------------

static void setup_grouped(fs_ext4_group_mode_t mode, uint32_t kb, uint32_t blocks) {
    setup();
    fs_ext4_group_set(&(fs_ext4_group_t){ mode, kb, FS_EXT4_GROUP_MS, blocks });
}

static void setup_default(void) {
    setup_grouped(FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS);
}

static uint32_t commits(void) {
    return fs_ext4_group_stats().commits;
}

// A call that doesn't join the group (a cut of a file in place): a transaction of its own.
// The file stays open until cut_close(): that close joins a stamp, which a test may not want yet.
static fs_file_t cut_f;
static bool cut_open;

static fs_err_t cut_to(const char *path, uint64_t size) {
    fs_err_t err = fs_open(&cut_f, &FS_USER, path, FS_O_READ | FS_O_WRITE);
    if (err != FS_OK)
        return err;
    cut_open = true;
    err = fs_seek(&cut_f, size);
    if (err == FS_OK)
        err = fs_truncate(&cut_f);
    return err;
}

static void cut_close(void) {
    if (cut_open)
        fs_close(&cut_f);
    cut_open = false;
}

// The board loses power now: the card keeps what it holds, and the next mount recovers it.
static void power_cut(void) {
    uint8_t *card = malloc(IMAGE_BYTES);
    if (!card)
        exit(1);
    memcpy(card, rd.image, IMAGE_BYTES);
    fs_unmount();                               // what it writes is undone below
    memcpy(rd.image, card, IMAGE_BYTES);
    free(card);
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
}

// `n` bytes of `big` from `off` at `path`, or false.
static const fs_cred_t *reader = &FS_USER;      // who looks: a test that gives a file away says so

static bool holds_from(const char *path, size_t off, size_t n) {
    static uint8_t got[sizeof big];
    fs_file_t f;
    fs_stat_t st;
    if (fs_stat(reader, path, &st) != FS_OK || st.size != n)
        return false;
    if (fs_open(&f, reader, path, FS_O_READ) != FS_OK)
        return false;
    size_t rc = 0;
    fs_err_t err = fs_read(&f, got, sizeof got, &rc);
    fs_close(&f);
    return err == FS_OK && rc == n && !memcmp(got, big + off, n);
}

static bool holds(const char *path, size_t n) {
    return holds_from(path, 0, n);
}

TEST(group_settings_are_brought_into_range) {
    fs_ext4_group_set(&(fs_ext4_group_t){ (fs_ext4_group_mode_t)9, 1, 1, 1 });
    fs_ext4_group_t g = fs_ext4_group_get();
    CHECK_EQ(g.mode, FS_EXT4_GROUP_SYNC);
    CHECK_EQ(g.kb, FS_EXT4_GROUP_KB_MIN);
    CHECK_EQ(g.ms, FS_EXT4_GROUP_MS_MIN);
    CHECK_EQ(g.blocks, FS_EXT4_GROUP_BLOCKS_MIN);
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_CLOSE, 1u << 30, 1u << 30, 1u << 30 });
    g = fs_ext4_group_get();
    CHECK_EQ(g.mode, FS_EXT4_GROUP_CLOSE);
    CHECK_EQ(g.kb, FS_EXT4_GROUP_KB_MAX);
    CHECK_EQ(g.ms, FS_EXT4_GROUP_MS_MAX);
    CHECK_EQ(g.blocks, FS_EXT4_GROUP_BLOCKS_MAX);
}

// Appends share a transaction until the group holds its size in file data: until then each is
// one card write, its data.
TEST(grouped_appends_commit_at_the_size) {
    setup_default();
    fill_big();
    fs_file_t f;
    size_t n;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE), FS_OK);
    uint64_t before = rd.writes;
    for (int i = 0; i < 63; i++)
        CHECK_EQ(fs_write(&f, big + i * 4096, 4096, &n), FS_OK);
    CHECK_EQ(rd.writes - before, 63);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_write(&f, big + 63 * 4096, 4096, &n), FS_OK);   // 256 KB
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_ext4_group_wait_ms(), UINT32_MAX);              // none open
    power_cut();
    CHECK(holds("/a", 256u << 10));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The blocks a group may hold end it too: with the least, a few small files; with many, none.
TEST(grouped_small_files_commit_at_the_blocks) {
    setup_grouped(FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS_MIN);
    fill_big();
    CHECK_EQ(write_file("/a", big, 4096), FS_OK);
    CHECK_EQ(write_file("/b", big, 4096), FS_OK);
    CHECK_EQ(write_file("/c", big, 4096), FS_OK);
    CHECK(commits() >= 1);
    setup_grouped(FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS_MAX);
    CHECK_EQ(write_file("/a", big, 4096), FS_OK);
    CHECK_EQ(write_file("/b", big, 4096), FS_OK);
    CHECK_EQ(write_file("/c", big, 4096), FS_OK);
    CHECK_EQ(commits(), 0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// fs_background() commits a group once it is as old as the setting, not before.
TEST(group_commits_at_its_age) {
    setup_default();
    bool more;
    CHECK_EQ(fs_ext4_group_wait_ms(), UINT32_MAX);
    CHECK_EQ(write_file("/a", "abc", 3), FS_OK);
    CHECK_EQ(fs_ext4_group_wait_ms(), FS_EXT4_GROUP_MS);
    ticks_now += FS_EXT4_GROUP_MS - 1;
    CHECK_EQ(fs_background(&more), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_ext4_group_wait_ms(), 1);
    ticks_now += 1;
    CHECK_EQ(fs_ext4_group_wait_ms(), 0);
    CHECK_EQ(fs_background(&more), FS_OK);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_ext4_group_wait_ms(), UINT32_MAX);
    power_cut();
    CHECK(exists("/a"));
    // The clock wraps: an age is a difference.
    ticks_now = UINT32_MAX - 10;
    CHECK_EQ(write_file("/b", "abc", 3), FS_OK);
    ticks_now += FS_EXT4_GROUP_MS;              // past zero
    CHECK_EQ(fs_ext4_group_wait_ms(), 0);
    CHECK_EQ(fs_background(&more), FS_OK);
    CHECK_EQ(commits(), 1);                     // since this mount
}

// A sync on one handle puts every handle's writes on the card.
TEST(sync_commits_every_handles_writes) {
    setup_default();
    fill_big();
    fs_file_t a, b;
    size_t n;
    CHECK_EQ(fs_open(&a, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&b, &FS_USER, "/b", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&a, big, 5000, &n), FS_OK);
    CHECK_EQ(fs_write(&b, big, 70000, &n), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_sync(&a), FS_OK);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_sync(&a), FS_OK);               // nothing new: nothing committed
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_write(&b, big + 70000, 10, &n), FS_OK);
    CHECK_EQ(fs_sync(&a), FS_OK);               // `a` wrote nothing since, `b` did
    CHECK_EQ(commits(), 2);
    power_cut();
    CHECK(holds("/a", 5000));
    CHECK(holds("/b", 70010));
    CHECK(exists("/d"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// In the default mode a close promises nothing: a reset straight after it may lose the file.
// In the mode where closes commit, the file is there.
TEST(close_commits_only_in_its_mode) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/c", big, 4096), FS_OK);
    CHECK_EQ(commits(), 0);
    power_cut();
    CHECK(!exists("/c"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    setup_grouped(FS_EXT4_GROUP_CLOSE, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS);
    CHECK_EQ(write_file("/c", big, 4096), FS_OK);
    CHECK_EQ(commits(), 1);
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/c", FS_O_READ), FS_OK);
    CHECK_EQ(write_file("/d", big, 10), FS_OK);
    CHECK_EQ(commits(), 2);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);  // in a group
    CHECK_EQ(fs_close(&r), FS_OK);              // a reader's close commits nothing
    CHECK_EQ(commits(), 2);
    power_cut();
    CHECK(holds("/c", 4096));
    CHECK(holds("/d", 10));
    CHECK(!exists("/e"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

TEST(sync_all_commits_with_no_handle) {
    setup_default();
    fill_big();
    CHECK_EQ(fs_sync_all(), FS_OK);             // nothing to commit
    CHECK_EQ(commits(), 0);
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), 1);
    power_cut();
    CHECK(holds("/a", 9000));
    fs_unmount();
    CHECK_EQ(fs_sync_all(), FS_NOCARD);
    CHECK_EQ(fsck(), 0);
}

TEST(unmount_commits_the_group) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
    CHECK_EQ(fs_ext4_mount_info().recovered, false);    // a clean stop
    CHECK(holds("/a", 9000));
    CHECK(exists("/d"));
}

// A writing call that doesn't join is a transaction of its own, after the group's commit.
TEST(a_call_that_does_not_join_commits_first) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_set_times(&FS_USER, "/a", fs_time_s(1600000000)), FS_OK);  // a time joins
    CHECK_EQ(commits(), 0);
    CHECK_EQ(cut_to("/a", 5000), FS_OK);                        // a cut in place doesn't
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_ext4_group_wait_ms(), UINT32_MAX);
    cut_close();
    power_cut();
    CHECK(holds("/a", 5000));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1600000000);
    // Switched to off with a group open: the next writing call ends it the same way.
    CHECK_EQ(write_file("/b", big, 10), FS_OK);
    CHECK_EQ(commits(), 0);
    fs_ext4_group_set(&group_off);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(commits(), 1);
    power_cut();
    CHECK(holds("/b", 10));
    CHECK(exists("/d"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A mode or an owner change joins the open group (#1457): SFTP makes a file private and then
// widens it, and a transaction of its own for that cost about 140 ms a file. Lost with the
// group, the change goes with the create it was grouped with.
TEST(a_mode_or_owner_change_joins_the_group) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_set_mode(&FS_USER, "/a", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/a", 1001, 1002), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a", 0640), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK(fs_ext4_group_wait_ms() != UINT32_MAX);       // one group is open
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), 1);
    power_cut();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.mode, 0640);
    CHECK_EQ(st.uid, 1001);
    CHECK_EQ(st.gid, 1002);
    fs_file_t refused;
    CHECK_EQ(fs_open(&refused, &FS_USER, "/a", FS_O_READ), FS_ACCES);
    reader = &FS_SYSTEM;                // the file is 1001's now, and 0640: nobody may not read it
    CHECK(holds("/a", 9000));
    reader = &FS_USER;
    // Cut with the group: the file and its mode are both gone, or both there.
    CHECK_EQ(write_file("/b", big, 10), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_USER, "/b", 0644), FS_OK);
    power_cut();
    CHECK(!exists("/b"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A file made private, written, and closed by `how`: 0 with a date (fs_close_at()), 1 with a
// date and a mode (fs_close_as()), 2 with a date and then its mode by its name. Then a sync. The
// block-device writes of it all.
#define AS_DATE 1500000000
static uint64_t staged_writes(int how) {
    uint64_t before = rd.writes;
    fs_file_t f;
    size_t put;
    const fs_time_t t = fs_time_s(AS_DATE);
    CHECK_EQ(fs_open(&f, &FS_USER, "/s.part", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE),
             FS_OK);
    CHECK_EQ(fs_write(&f, big, 9000, &put), FS_OK);
    if (how == 1)
        CHECK_EQ(fs_close_as(&f, &FS_USER, &t, 0644), FS_OK);
    else
        CHECK_EQ(fs_close_at(&f, t), FS_OK);
    if (how == 2)
        CHECK_EQ(fs_set_mode(&FS_USER, "/s.part", 0644), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/s.part", &st), FS_OK);
    CHECK_EQ(st.mode, how ? 0644 : 0600);
    CHECK_EQ(st.mtime.sec, AS_DATE);
    return rd.writes - before;
}

// fs_close_as() costs the card what fs_close_at() costs it, in every grouping mode: the mode is
// in the close's own write of the inode, and joins the group the file's other changes are in.
// Where a close ends a transaction (grouping off, or closes that commit), a mode set by name
// afterwards is one more.
TEST(close_as_writes_the_card_as_close_at_does) {
    static const fs_ext4_group_mode_t modes[] = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_CLOSE,
                                                  FS_EXT4_GROUP_SYNC };
    fill_big();
    for (unsigned m = 0; m < 3; m++) {
        uint64_t w[3];
        uint32_t groups[3];
        for (int how = 0; how < 3; how++) {
            setup_grouped(modes[m], FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS);
            w[how] = staged_writes(how);
            groups[how] = commits();
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
        CHECK_EQ(w[1], w[0]);
        CHECK_EQ(groups[1], groups[0]);
        if (modes[m] != FS_EXT4_GROUP_SYNC)
            CHECK(w[2] > w[0]);
    }
    // In the default mode the close commits nothing by itself: one group is open after it.
    setup_default();
    fs_file_t f;
    const fs_time_t t = fs_time_s(AS_DATE);
    CHECK_EQ(fs_open(&f, &FS_USER, "/g", FS_O_WRITE | FS_O_CREATE | FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_close_as(&f, &FS_USER, &t, 0644), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK(fs_ext4_group_wait_ms() != UINT32_MAX);
}

// Cut with its group, a file closed with a date and a mode is gone with both, as its create is;
// once the group is on the card it has both.
TEST(close_as_is_lost_or_kept_with_the_files_group) {
    setup_default();
    fill_big();
    fs_file_t f;
    size_t put;
    fs_time_t t = fs_time_s(AS_DATE);
    for (int synced = 0; synced < 2; synced++) {
        CHECK_EQ(fs_open(&f, &FS_USER, "/p", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE),
                 FS_OK);
        CHECK_EQ(fs_write(&f, big, 5000, &put), FS_OK);
        CHECK_EQ(fs_close_as(&f, &FS_USER, &t, 0640), FS_OK);
        if (synced)
            CHECK_EQ(fs_sync_all(), FS_OK);
        power_cut();
        CHECK_EQ(exists("/p"), synced);
    }
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/p", &st), FS_OK);
    CHECK_EQ(st.mode, 0640);
    CHECK_EQ(st.mtime.sec, AS_DATE);
    CHECK(holds("/p", 5000));
    // An older file, its create long on the card: the close's date and mode are lost together
    // with the group, and the file is as it was.
    CHECK_EQ(fs_open(&f, &FS_USER, "/p", FS_O_WRITE), FS_OK);
    t = fs_time_s(AS_DATE + 5);
    CHECK_EQ(fs_close_as(&f, &FS_USER, &t, 0666), FS_OK);
    power_cut();
    CHECK_EQ(fs_stat(&FS_USER, "/p", &st), FS_OK);
    CHECK_EQ(st.mode, 0640);
    CHECK_EQ(st.mtime.sec, AS_DATE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The card fails the close's write: the close says so (where the write waits in a group, the
// sync that commits the group does), and the file has the mode it had, as the layer reads it
// then and as the card has it after a new mount. On a card that is read-only by then the close
// writes nothing and says FS_ROFS. In the three grouping modes.
TEST(close_as_on_a_card_that_fails_leaves_the_mode) {
    static const fs_ext4_group_mode_t modes[] = { FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_CLOSE,
                                                  FS_EXT4_GROUP_SYNC };
    for (unsigned m = 0; m < 3; m++) {
        bool waits = modes[m] == FS_EXT4_GROUP_SYNC;
        for (int already = 0; already < 2; already++) {
            setup_grouped(modes[m], FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS);
            fs_file_t w;
            size_t n;
            const fs_time_t t = fs_time_s(AS_DATE);
            CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE | FS_O_CREATE | FS_O_PRIVATE), FS_OK);
            CHECK_EQ(fs_close(&w), FS_OK);
            CHECK_EQ(fs_sync_all(), FS_OK);         // on the card, private
            CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_write(&w, "abc", 3, &n), FS_OK);
            card_fails_writes();
            if (already) {
                CHECK(fs_mkdir(&FS_USER, "/d") != FS_OK || fs_sync_all() != FS_OK);
                CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
                CHECK_EQ(fs_close_as(&w, &FS_USER, &t, 0666), FS_ROFS);
            } else {
                CHECK_EQ(fs_close_as(&w, &FS_USER, &t, 0666), waits ? FS_OK : FS_IO);
                if (waits)
                    CHECK(fs_sync_all() != FS_OK);  // the group is lost, the close's write in it
                CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
            }
            card_works();
            CHECK_EQ(fs_close(&w), FS_STALE);       // closed all the same
            fs_stat_t st;
            CHECK_EQ(fs_stat(&FS_USER, "/w", &st), FS_OK);
            CHECK_EQ(st.mode, 0600);
            recover_and_check();
            mount_or_die();
            CHECK_EQ(fs_stat(&FS_USER, "/w", &st), FS_OK);
            CHECK_EQ(st.mode, 0600);
            CHECK(st.mtime.sec != AS_DATE);
        }
    }
}

static void heap_leaves(size_t left);

// --- the card's open write -------------------------------------------------------------------
//
// The card's driver leaves a write open behind its last block, until a write elsewhere or its sync
// ends it (a read does not always get to the card). What is in it may be lost with the power.
static struct { uint64_t sector; uint32_t count; uint8_t *was; } open_w[256];
static unsigned open_n;
static uint64_t open_end;
static unsigned commit_blocks;              // of the journal, seen

static void open_write_ends(void) {
    while (open_n)
        free(open_w[--open_n].was);
}

static void watch_open_write(void *ctx, uint64_t sector, uint32_t count, const void *buf) {
    (void)ctx;
    static const uint8_t commit[8] = { 0xc0, 0x3b, 0x39, 0x98, 0, 0, 0, 2 };
    commit_blocks += !memcmp(buf, commit, sizeof commit);
    if (sector != open_end || open_n == sizeof open_w / sizeof open_w[0])
        open_write_ends();
    open_end = sector + count;
    open_w[open_n].sector = sector;
    open_w[open_n].count = count;
    CHECK((open_w[open_n].was = malloc(count * 512u)) != NULL);
    memcpy(open_w[open_n++].was, rd.image + sector * 512, count * 512u);    // before it lands
}

static void power_cut_in_the_open_write(void) {
    rd.on_write = NULL;
    CHECK(open_n > 0);
    for (unsigned i = open_n; i--;)
        memcpy(rd.image + open_w[i].sector * 512, open_w[i].was, open_w[i].count * 512u);
    open_write_ends();
    power_cut();
}

static fs_err_t by_age(void) {
    bool more;
    ticks_now += 5000;
    return fs_background(&more);
}
static fs_err_t by_close(void) { return write_file("/closed", big, 100); }
static fs_err_t by_replace(void) { return fs_rename(&FS_USER, "/new", "/old", FS_RENAME_REPLACE); }
static fs_err_t by_a_call_that_doesnt_join(void) {
    fs_err_t err = cut_to("/keep", 50);
    cut_close();
    return err;
}

// Whatever commits a group, the group outlives the open write, without the driver's sync: what
// lwext4 writes after each commit, elsewhere, has ended the commit's own. With little in the group
// and with much; the log is empty before the first commit and not before the next.
TEST(a_commit_outlives_the_open_write) {
    static const struct {
        const char *name;
        fs_err_t (*run)(void);
        fs_ext4_group_mode_t mode;
    } ways[] = {
        { "its age", by_age, FS_EXT4_GROUP_SYNC },
        { "a close", by_close, FS_EXT4_GROUP_CLOSE },
        { "a replace", by_replace, FS_EXT4_GROUP_SYNC },
        { "a call that doesn't join", by_a_call_that_doesnt_join, FS_EXT4_GROUP_SYNC },
    };
    fill_big();
    for (size_t w = 0; w < sizeof ways / sizeof ways[0]; w++)
        for (int much = 0; much < 2; much++)
            for (int again = 0; again < 2; again++) {
                setup_grouped(FS_EXT4_GROUP_SYNC, 256, 64);
                CHECK_EQ(write_file("/keep", big, 100), FS_OK);
                CHECK_EQ(write_file("/old", big, 5000), FS_OK);
                CHECK_EQ(write_file("/new", big, 7000), FS_OK);
                CHECK_EQ(fs_sync_all(), FS_OK);
                if (!again) {                   // a new mount: the log is empty
                    fs_unmount();
                    mount_or_die();
                }
                CHECK_EQ(fs_set_mode(&FS_USER, "/keep", 0600), FS_OK);
                for (int i = 0; much && i < 10; i++) {
                    char name[16];
                    snprintf(name, sizeof name, "/d%d", i);
                    CHECK_EQ(fs_mkdir(&FS_USER, name), FS_OK);
                }
                CHECK(ext4_trans_group_blocks("/") > 0);
                fs_ext4_group_set(&(fs_ext4_group_t){ ways[w].mode, 256, FS_EXT4_GROUP_MS, 64 });
                unsigned f = flushes;
                open_end = commit_blocks = 0;
                rd.on_write = watch_open_write;
                CHECK_EQ(ways[w].run(), FS_OK);
                CHECK(commit_blocks > 0);
                CHECK_EQ(flushes, f);
                power_cut_in_the_open_write();
                fs_stat_t st;
                CHECK_EQ(fs_stat(&FS_USER, "/keep", &st), FS_OK);
                bool kept = st.mode == 0600 && (!much || (exists("/d0") && exists("/d9")));
                if (ways[w].run == by_close)
                    kept = kept && holds("/closed", 100);
                if (ways[w].run == by_replace)
                    kept = kept && holds("/old", 7000);
                if (ways[w].run == by_a_call_that_doesnt_join)
                    kept = kept && holds("/keep", 50);      // its own commit, after the group's
                if (!kept)
                    printf("  committed by %s, %s, %s: lost\n", ways[w].name,
                           much ? "much" : "little", again ? "again" : "the first");
                CHECK(kept);
                fs_unmount();
                CHECK_EQ(fsck(), 0);
            }
}

// --- a replace in the open group -------------------------------------------------------------

static fs_err_t over(const char *from, const char *to) {
    return fs_rename(&FS_USER, from, to, FS_RENAME_REPLACE);
}

// The removal directory is there (the first replace makes it, a transaction of its own), /older and
// /state are on the card, and a group is open with /g and the new file.
static void setup_replace(void) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/older", big, 10), FS_OK);
    CHECK_EQ(write_file("/part", big, 9000), FS_OK);
    CHECK_EQ(over("/part", "/older"), FS_OK);
    CHECK_EQ(write_file("/state", big, 5000), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(write_file("/g", big, 3000), FS_OK);
    CHECK_EQ(write_file("/part", big, 7000), FS_OK);
    CHECK(ext4_trans_group_blocks("/") > 0);
}

// One commit before the answer, with what was in the group; the removal in the next group, which
// goes to the card before the next call that may allocate: a create, or another replace.
TEST(a_replace_is_one_commit) {
    setup_replace();
    uint32_t c = commits();
    CHECK_EQ(over("/part", "/state"), FS_OK);
    CHECK_EQ(commits(), c + 1);
    power_cut();
    CHECK(holds("/state", 7000) && holds("/g", 3000) && !exists("/part"));
    // Saves without a pause: two commits each.
    for (int i = 0; i < 2; i++) {
        CHECK_EQ(write_file("/part", big, 7000), FS_OK);
        CHECK_EQ(over("/part", "/state"), FS_OK);
    }
    c = commits();
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(write_file("/part", big, 7000), FS_OK);
        CHECK_EQ(commits(), c + 1);
        CHECK_EQ(over("/part", "/state"), FS_OK);
        CHECK_EQ(commits(), c + 2);
        c += 2;
    }
    // Two replaces with no create between.
    CHECK_EQ(write_file("/one", big, 100), FS_OK);
    CHECK_EQ(write_file("/two", big, 200), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    c = commits();
    CHECK_EQ(over("/one", "/state"), FS_OK);
    CHECK_EQ(commits(), c + 1);
    CHECK_EQ(over("/two", "/state"), FS_OK);
    CHECK_EQ(commits(), c + 3);
    power_cut();
    CHECK(holds("/state", 200));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The old file's removal is refused (its flags forbid it): the save stands, with what was in the
// group, and the card stays writable.
TEST(a_replaced_file_that_cant_be_removed) {
    setup_replace();
    CHECK_EQ(fs_sync_all(), FS_OK);
    inode_edit("/state", EXT4_INODE_FLAG_IMMUTABLE, NULL);
    CHECK_EQ(write_file("/g2", big, 3000), FS_OK);          // the group it joins
    CHECK(ext4_trans_group_blocks("/") > 0);
    CHECK_EQ(over("/part", "/state"), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    power_cut();
    CHECK(holds("/state", 7000) && holds("/g2", 3000) && holds("/older", 9000));
    CHECK_EQ(write_file("/after", big, 100), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// lwext4 asks the time as it changes a directory: the cache's clean blocks given back there, as a
// short heap does in the middle of a call, so that what the call needs next is read again.
static fs_time_t now_and_trim(void) {
    ext4_cache_trim("/", false);
    return fs_time_s(1700000000);
}

// Each card write, then each read, of a replace fails in turn. After the next mount there is the old
// file or the new one, whole. Where the old one stands because the call failed partway, the open
// group went with it, and nothing older.
TEST(a_replace_that_fails_partway_takes_the_open_group) {
    static const char *const from = "/from/part", *const to = "/to/state";
    setup_replace();
    CHECK_EQ(fs_mkdir(&FS_USER, "/from"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/to"), FS_OK);
    for (int i = 0; i < 400; i++) {
        char name[64];
        snprintf(name, sizeof name, "/%s/a-name-of-some-length-%03d", i & 1 ? "from" : "to", i);
        CHECK_EQ(write_file(name, "", 0), FS_OK);
    }
    CHECK_EQ(write_file(to, big, 5000), FS_OK);
    fs_unmount();
    uint8_t *card = malloc(IMAGE_BYTES);
    CHECK(card);
    memcpy(card, rd.image, IMAGE_BYTES);
    for (int reads = 0; reads < 2; reads++) {
        unsigned ro_cases = 0, refused = 0, with_group = 0, k = 1;
        for (bool met = true; met; k++) {
            memcpy(rd.image, card, IMAGE_BYTES);
            fs_ext4_device_t d = device(test_params);
            d.now = now_and_trim;
            fs_ext4_attach(&d);
            mount_or_die();
            CHECK_EQ(write_file("/g2", big, 3000), FS_OK);          // the open group
            CHECK_EQ(write_file(from, big, 7000), FS_OK);
            CHECK(ext4_trans_group_blocks("/") > 0);
            ext4_cache_trim("/", true);
            uint64_t *at = reads ? &rd.reads : &rd.writes, first = *at + k;
            *(reads ? &rd.fail_read_from : &rd.fail_write_from) = first;
            *(reads ? &rd.fail_read_count : &rd.fail_write_count) = 1;
            fs_err_t err = over(from, to);
            met = *at >= first;
            card_works();
            bool lost = fs_ext4_read_only() != FS_EXT4_WRITABLE;
            fs_ext4_group_stats_t g = fs_ext4_group_stats();
            if (!lost)                          // refused: the group is still there
                CHECK_EQ(fs_sync_all(), FS_OK);
            power_cut();
            CHECK(holds("/older", 9000));
            bool was = holds(to, 5000), is = holds(to, 7000);
            CHECK(was != is);
            CHECK(err != FS_OK || is);
            CHECK(holds("/g2", 3000) == !(lost && was));
            if (met) {
                ro_cases += lost;
                refused += !lost && err != FS_OK;
                if (lost && was) {
                    with_group++;
                    CHECK(g.lost_changes > 0 && g.lost_bytes == 10000);     // decision 45
                }
            }
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
        printf("  %s: %u fail, read-only %u, refused %u; the open group lost %u\n",
               reads ? "reads" : "writes", k - 2, ro_cases, refused, with_group);
        CHECK(with_group > 0);
    }
    free(card);
}

// On a heap short of any length, a group open: saved, or refused with the card writable and nothing
// of the group lost (a refused replace may have committed it).
TEST(a_replace_on_a_short_heap) {
    unsigned saved = 0, refused = 0, joined = 0;
    for (size_t left = 1024; left < 200 * 1024; left += 2048) {
        setup_replace();
        uint32_t c = commits();
        heap_leaves(left);
        fs_err_t err = over("/part", "/state");
        heap_has_all();
        CHECK(err == FS_OK || err == FS_NOMEM);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        saved += err == FS_OK;
        refused += err != FS_OK;
        joined += err == FS_OK && commits() == c + 1;
        CHECK_EQ(fs_sync_all(), FS_OK);
        power_cut();
        CHECK(holds("/g", 3000) && holds("/older", 9000));
        CHECK(holds("/state", err == FS_OK ? 7000 : 5000));
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    printf("  saved %u, refused %u\n", saved, refused);
    CHECK(saved && refused && joined);
}

// Deletes share a group; a group that holds what they freed is committed before a call that
// may allocate, so that nothing is written into blocks the card still gives to the deleted.
TEST(freed_blocks_wait_for_their_commit) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 40000), FS_OK);
    CHECK_EQ(write_file("/b", big, 40000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_remove(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(commits(), 1);                     // both in one group
    fs_stat_t st;
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/b", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close_at(&f, fs_time_s(1600000000)), FS_OK);       // a stamp allocates nothing
    CHECK_EQ(commits(), 1);
    CHECK_EQ(write_file("/c", big + 3, 40000), FS_OK);  // a create: the frees go first
    CHECK_EQ(commits(), 2);
    power_cut();                                // the deletes are on the card, "/c" is not
    CHECK(!exists("/a"));
    CHECK(!exists("/d"));
    CHECK(!exists("/c"));
    CHECK(holds("/b", 40000));
    CHECK_EQ(fs_stat(&FS_USER, "/b", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1600000000);
    // The other order needs no commit: a file made and deleted in one group.
    CHECK_EQ(write_file("/e", big, 40000), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(commits(), 0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A staged file: after a reset, nothing, or the whole file under its final name.
TEST(staged_file_is_whole_or_absent) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/s.part", big, 100000), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/s.part", "/s.bin", 0), FS_OK);
    CHECK_EQ(commits(), 0);
    power_cut();
    CHECK(!exists("/s.part"));
    CHECK(!exists("/s.bin"));
    CHECK_EQ(write_file("/s.part", big, 100000), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/s.part", "/s.bin", 0), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    power_cut();
    CHECK(!exists("/s.part"));
    CHECK(holds("/s.bin", 100000));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A commit that fails loses the group: the card is read-only, what the group held is counted
// for the log line, a handle with unsynced writes says FS_ROFS, and the next mount is clean.
TEST(a_lost_group_is_counted) {
    setup_default();
    fill_big();
    fs_file_t w;
    size_t n;
    CHECK_EQ(write_file("/a", big, 8192), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&w, big, 1000, &n), FS_OK);
    card_fails_writes();
    CHECK(fs_sync_all() != FS_OK);
    card_works();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    fs_ext4_group_stats_t st = fs_ext4_group_stats();
    CHECK_EQ(st.commits, 0);
    CHECK_EQ(st.lost_bytes, 9192);
    CHECK_EQ(st.lost_changes, 4);               // two creates, a close's stamp, a mkdir
    CHECK_EQ(fs_sync_all(), FS_ROFS);
    CHECK_EQ(fs_sync(&w), FS_ROFS);
    CHECK_EQ(fs_close(&w), FS_ROFS);
    writes_refused();
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);                // nothing more written
    recover_and_check();
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
    CHECK(!exists("/a"));
    CHECK(!exists("/d"));
    CHECK(!exists("/w"));
    CHECK_EQ(fs_ext4_group_stats().lost_bytes, 0);      // a new mount, a new count
}

// readonly_close_of_written_handle's promise with calls grouped (§16): what was synced before
// the failure is on the card after recovery, what was written after it is not, and the handle
// that wrote it is told at its next write, sync and close.
TEST(grouped_readonly_close_of_written_handle) {
    setup_default();
    fs_file_t w, r;
    size_t n;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&w, "abc", 3, &n), FS_OK);
    CHECK_EQ(fs_sync(&w), FS_OK);
    CHECK_EQ(fs_write(&w, "def", 3, &n), FS_OK);        // returned, and only in the group
    card_fails_writes();
    CHECK(fs_sync_all() != FS_OK);
    card_works();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK_EQ(fs_write(&w, "g", 1, &n), FS_ROFS);
    CHECK_EQ(fs_sync(&w), FS_ROFS);
    CHECK_EQ(fs_close(&w), FS_ROFS);
    CHECK_EQ(fs_close(&w), FS_STALE);                   // closed all the same
    recover_and_check();
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
    CHECK_EQ(fs_open(&r, &FS_USER, "/w", FS_O_READ), FS_OK);
    char buf[8];
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 3);                                     // what was synced
    CHECK(!memcmp(buf, "abc", 3));
    CHECK_EQ(fs_close(&r), FS_OK);
}

// An emptying open of a short file with a group open (found in review, #1324): it starts no
// transaction in ext4_fopen2(), and lwext4's truncation took the group for its caller's, so
// the blocks it freed were in the group with no commit before the next allocation. Now the
// truncation commits the group and runs in its own transaction.
TEST(grouped_emptying_open_commits_the_group) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 40000), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    uint32_t c0 = commits();
    CHECK_EQ(write_file("/z", big, 10), FS_OK);         // a group is open
    CHECK_EQ(commits(), c0);
    fs_file_t f;
    size_t n;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK(commits() > c0);
    CHECK_EQ(fs_ext4_group_wait_ms(), UINT32_MAX);      // and the emptying is committed too
    CHECK_EQ(fs_write(&f, big + 100000, 40000, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    power_cut();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK(st.size == 0 || holds_from("/a", 100000, 40000));
    CHECK(holds("/z", 10));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The emptying open's two commits (the group's, then the truncation's) are made with lwext4's
// cache holding writes back (ext4_fopen2()), so both wait for their checkpoint, and here both
// hold the same blocks: the inode table's, the bitmap's, the group descriptors'. lwext4 then
// left the second in the queue for good: the log's start never moved again, and the next
// mount after a cut replayed every transaction since, old extent blocks over newer file data
// included (found by the review's random workload; lib/lwext4/SOS-CHANGES.md).
TEST(grouped_emptying_open_leaves_no_checkpoint_waiting) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 40000), FS_OK);
    CHECK_EQ(write_file("/z", big, 10), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_file_t f;
    size_t n;
    CHECK_EQ(fs_open(&f, &FS_USER, "/z", FS_O_WRITE | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_write(&f, big, 9000, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(fs_ext4_group_wait_ms() != UINT32_MAX);       // a group is open, with only those blocks
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK(TAILQ_EMPTY(&ext4_mount_fs("/")->jbd_journal->cp_queue));
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The same, with the freed blocks going to another file: after a cut the emptied file is
// empty, and never holds the other file's data.
TEST(grouped_emptying_open_then_another_file) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 40000), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(write_file("/z", big, 10), FS_OK);         // a group is open
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(write_file("/b", big + 200000, 40000), FS_OK);
    power_cut();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.size, 0);
    CHECK(!exists("/b") || holds_from("/b", 200000, 40000));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The commit the freed-blocks rule makes before a call fails: what the group held is counted
// as lost, as when any other commit fails (found in review).
TEST(grouped_loss_is_counted_when_the_rules_commit_fails) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/b", big, 100), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(write_file("/c", big, 5000), FS_OK);       // 5000 bytes and changes in the group
    CHECK_EQ(fs_remove(&FS_USER, "/b"), FS_OK);         // frees
    card_fails_writes();
    fs_err_t err = write_file("/d", big, 10);           // may allocate: commits first, which fails
    card_works();
    CHECK(err != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    fs_ext4_group_stats_t st = fs_ext4_group_stats();
    CHECK_EQ(st.lost_bytes, 5000);
    CHECK(st.lost_changes >= 3);
    recover_and_check();
}

// The commit lwext4 makes of the open group at the start of a call that does
// not join (__ext4_trans_start) fails. The call fails, the card is read-only, the group is
// counted as lost, and the card recovers clean.
TEST(grouped_commit_failing_at_a_nonjoining_calls_start) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/keep", big, 100), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);       // in the open group
    CHECK_EQ(commits(), 0 + 1);
    card_fails_writes();
    fs_err_t err = cut_to("/keep", 50);                  // doesn't join: commits the group first
    card_works();
    cut_close();
    CHECK(err != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    fs_ext4_group_stats_t st = fs_ext4_group_stats();
    CHECK_EQ(st.lost_bytes, 9000);
    CHECK(st.lost_changes >= 2);
    CHECK_EQ(fs_sync_all(), FS_ROFS);
    recover_and_check();
}

// A joining call refused before it changed a block (a name that exists)
// leaves the open group as it was: the card stays writable, nothing is lost, and a sync
// commits what the group held.
TEST(grouped_refused_call_leaves_the_group) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(commits(), 0);
    CHECK(fs_mkdir(&FS_USER, "/d") != FS_OK);           // exists: refused, nothing changed
    CHECK(fs_mkdir(&FS_USER, "/nowhere/d") != FS_OK);   // no parent
    CHECK(fs_remove(&FS_USER, "/missing") != FS_OK);
    CHECK(fs_rename(&FS_USER, "/missing", "/m2", 0) != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_ext4_group_stats().lost_changes, 0);
    CHECK_EQ(commits(), 0);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), 1);
    power_cut();
    CHECK(holds("/a", 9000));
    CHECK(exists("/d"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The same on a full card, where the refusal comes from inside lwext4, after the call joined
// the group: no room for a new directory. Nothing of the call's was changed, so the group
// stays (__ext4_trans_abort()), the card stays writable, and a sync commits what it held.
TEST(grouped_call_refused_for_room_leaves_the_group) {
    setup_default();
    fill_card();
    CHECK_EQ(fs_sync_all(), FS_OK);
    uint32_t c0 = commits();
    CHECK_EQ(fs_set_times(&FS_USER, "/fill", fs_time_s(1600000000)), FS_OK);   // opens a group
    CHECK(fs_ext4_group_wait_ms() != UINT32_MAX);
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_NOSPC);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_ext4_group_stats().lost_changes, 0);
    CHECK_EQ(commits(), c0);
    CHECK(fs_ext4_group_wait_ms() != UINT32_MAX);                   // still open
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), c0 + 1);
    power_cut();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/fill", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1600000000);
    CHECK(!exists("/dir"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// One write, or one allocation, fails inside a call that does not join while a
// group is open: each in turn, so that some land in the commit of the group that lwext4 makes at
// the call's start (__ext4_trans_start). Either the card is read-only and the loss counted, or
// the call worked and the group is on the card after a power cut.
TEST(grouped_one_failure_in_a_nonjoining_calls_commit) {
    unsigned ro_cases = 0, ok_cases = 0;
    for (int kind = 0; kind < 2; kind++) {
        for (unsigned k = 1; k <= 40; k++) {
            setup_default();
            fill_big();
            CHECK_EQ(write_file("/keep", big, 100), FS_OK);
            CHECK_EQ(fs_sync_all(), FS_OK);
            CHECK_EQ(write_file("/a", big, 9000), FS_OK);   // in the open group
            CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
            if (kind == 0) {
                rd.fail_write_from = rd.writes + k;
                rd.fail_write_count = 1;
            } else {
                ramdisk_alloc_fail_at = ramdisk_allocs + k;
            }
            fs_err_t err = cut_to("/keep", 50);
            card_works();
            cut_close();
            ramdisk_alloc_fail_at = 0;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
                ro_cases++;
                CHECK(err != FS_OK);
                recover_and_check();
                continue;
            }
            ok_cases++;
            if (err == FS_OK) {
                power_cut();
                CHECK(holds("/a", 9000));
                CHECK(exists("/d"));
            }
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
    }
    printf("  (%u read-only, %u writable)\n", ro_cases, ok_cases);
    CHECK(ro_cases > 0);
}

// An rmdir alone frees a block (the directory's own): the group that holds it is committed
// before a call that may allocate, as after a file's removal.
TEST(grouped_rmdir_frees_wait_for_their_commit) {
    setup_default();
    fill_big();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(write_file("/c", big, 40000), FS_OK);      // a create: the rmdir's frees go first
    CHECK_EQ(commits(), 2);
    power_cut();
    CHECK(!exists("/d"));
    CHECK(!exists("/c"));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A sync's last step is the driver's: it finishes the write the card still holds open, also
// when no group is open (an earlier commit at a limit may be what it holds). Writes and closes
// ask for nothing. Its failure is a write's: the sync fails and the card is read-only.
TEST(grouped_sync_finishes_the_drivers_write) {
    setup_default();
    fill_big();
    unsigned before = flushes;
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(flushes, before);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(flushes, before + 1);
    CHECK_EQ(fs_sync_all(), FS_OK);                     // nothing held back: still asked
    CHECK_EQ(flushes, before + 2);
    fs_file_t f;
    size_t put = 0;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_write(&f, big, 100, &put), FS_OK);
    CHECK_EQ(fs_sync(&f), FS_OK);                       // a handle's sync too
    CHECK_EQ(flushes, before + 3);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(flushes, before + 3);
    CHECK_EQ(write_file("/b", big, 100), FS_OK);
    flush_fails = true;
    CHECK_EQ(fs_sync_all(), FS_IO);
    flush_fails = false;
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK_EQ(fs_sync_all(), FS_ROFS);
    recover_and_check();
}

// The card's settings from the configuration's fields (fs/ext4_card.h): an unset field is the
// board's default (here the host's, the Pico 2 W's 8 blocks), a set one is taken as it is, and
// the stored modes are the backend's three.
TEST(group_settings_from_the_configuration) {
    sos_config_t c;
    memset(&c, 0, sizeof c);
    fs_ext4_group_t g = ext4_card_group(&c);
    CHECK_EQ(g.mode, FS_EXT4_GROUP_SYNC);
    CHECK_EQ(g.kb, FS_EXT4_GROUP_KB);
    CHECK_EQ(g.ms, FS_EXT4_GROUP_MS);
    CHECK_EQ(g.blocks, EXT4_CARD_GROUP_BLOCKS);
    CHECK_EQ(EXT4_CARD_GROUP_BLOCKS, 8);
    c.ext4_group_mode = CONFIG_EXT4_GROUP_OFF;
    c.ext4_group_kb = 1024;
    c.ext4_group_ms = 5000;
    c.ext4_group_blocks = 32;
    g = ext4_card_group(&c);
    CHECK_EQ(g.mode, FS_EXT4_GROUP_OFF);
    CHECK_EQ(g.kb, 1024);
    CHECK_EQ(g.ms, 5000);
    CHECK_EQ(g.blocks, 32);
    c.ext4_group_mode = CONFIG_EXT4_GROUP_CLOSE;
    CHECK_EQ(ext4_card_group(&c).mode, FS_EXT4_GROUP_CLOSE);
    c.ext4_group_mode = CONFIG_EXT4_GROUP_SYNC;
    CHECK_EQ(ext4_card_group(&c).mode, FS_EXT4_GROUP_SYNC);
    // Every value the configuration accepts is one the backend takes unchanged.
    c.ext4_group_kb = CONFIG_EXT4_GROUP_KB_MAX;
    c.ext4_group_ms = CONFIG_EXT4_GROUP_MS_MIN;
    c.ext4_group_blocks = CONFIG_EXT4_GROUP_BLOCKS_MIN;
    g = ext4_card_group(&c);
    fs_ext4_group_set(&g);
    fs_ext4_group_t got = fs_ext4_group_get();
    CHECK(got.kb == g.kb && got.ms == g.ms && got.blocks == g.blocks && got.mode == g.mode);
}

// A group that left less than the reserve is committed before the next call joins, which then
// starts a transaction of its own and asks the budget (decision 33): refused or not, at its
// start, with the card writable.
TEST(a_group_short_of_the_reserve_is_committed) {
    setup_default();
    fill_big();
    CHECK_EQ(write_file("/a", big, 9000), FS_OK);
    CHECK_EQ(commits(), 0);
    ext4_mem_set_budget(held_trimmed() + FS_EXT4_ROOM_JOIN - 1);
    fs_err_t err = fs_mkdir(&FS_USER, "/d");
    CHECK(err == FS_OK || err == FS_NOMEM);
    CHECK_EQ(commits(), 1);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    power_cut();
    CHECK(holds("/a", 9000));
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Creates and removes share commits within the Pico 2 W's budget too.
TEST(small_calls_share_commits) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    ext4_mem_set_budget(64u * 1024u);
    char path[] = "/00";
    for (int gone = 0; gone < 2; gone++) {
        const uint32_t before = commits();
        for (int i = 0; i < 40; i++) {
            path[1] = (char)('0' + i / 10), path[2] = (char)('0' + i % 10);
            CHECK_EQ(gone ? fs_remove(&FS_USER, path) : write_file(path, big, 1000), FS_OK);
        }
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK(commits() - before <= (gone ? 20 : 8));
    }
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}


// 40 directories renamed: the card reads it took. Between the calls lwext4 stays in its budget.
static uint64_t renames_read(size_t heap) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    ext4_mem_set_budget(64u * 1024u);
    char from[] = "/exg/w/d00", to[] = "/exg/w/e00";
    CHECK_EQ(fs_mkdir(&FS_USER, "/exg"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/exg/w"), FS_OK);
    uint64_t reads = 0;
    for (int moved = 0; moved < 2; moved++) {
        CHECK_EQ(fs_sync_all(), FS_OK);
        heap_leaves(heap);
        reads = rd.reads;
        for (int i = 0; i < 40; i++) {
            from[8] = to[8] = (char)('0' + i / 10), from[9] = to[9] = (char)('0' + i % 10);
            CHECK_EQ(moved ? fs_rename(&FS_USER, from, to, 0) : fs_mkdir(&FS_USER, from), FS_OK);
            CHECK(held() <= 64u * 1024u);
        }
    }
    reads = rd.reads - reads;
    heap_has_all();
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    return reads;
}

// The open group's blocks don't take the lookups' places in the cache, unless the heap is short.
TEST(a_group_leaves_the_cache_to_the_lookups) {
    const uint64_t roomy = renames_read(0), low = renames_read(100u * 1024u);
    printf("  40 renames: %u card reads, %u with the heap short\n", (unsigned)roomy, (unsigned)low);
    CHECK(roomy * 3 < low * 2);
}

// The heap gets short while a group is open: what the cache took beyond its threshold goes back at
// the next background step, the group stays, and nothing fails. After a commit it goes back too.
TEST(a_short_heap_takes_the_cache_back_from_a_group) {
    fill_big();
    for (int low = 0; low < 2; low++) {
        setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
        ext4_mem_set_budget(64u * 1024u);
        char dir[] = "/a", file[] = "/a/f";
        for (int i = 0; i < 16; i++) {
            dir[1] = file[1] = (char)('a' + i);
            CHECK_EQ(fs_mkdir(&FS_USER, dir), FS_OK);
            CHECK_EQ(write_file(file, big, 1000), FS_OK);
        }
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(write_file("/new", big, 1000), FS_OK);     // the open group
        const int group = ext4_trans_group_blocks("/");
        CHECK(group > 0);
        for (int i = 0; i < 16; i++) {
            file[1] = (char)('a' + i);
            CHECK(exists(file));
        }
        CHECK(rd.bd.bc->ref_blocks > 8);
        CHECK(held() <= 64u * 1024u);
        bool more;
        CHECK_EQ(fs_background(&more), FS_OK);
        CHECK(rd.bd.bc->ref_blocks > 8);        // the heap has room: it stays
        if (low)
            heap_leaves(40u * 1024u);
        else
            CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(fs_background(&more), FS_OK);
        CHECK(rd.bd.bc->ref_blocks <= 8);
        CHECK_EQ(ext4_trans_group_blocks("/"), low ? group : -1);
        for (int i = 0; i < 16; i++) {          // and it doesn't grow again
            file[1] = (char)('a' + i);
            CHECK(exists(file));
        }
        CHECK(rd.bd.bc->ref_blocks <= 8);
        heap_has_all();
        CHECK_EQ(write_file("/after", big, 1000), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(0);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// Grouping works within the Pico 2 W's budget (64 KB, 8 blocks): the room a call asks for is
// what it needs, so a file's writes share commits. With one reserve of 48 KB for every call each
// 4 KB write was committed by itself: 258 commits and 2,576 card writes for this file.
TEST(writes_share_commits_under_the_boards_budget) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    ext4_mem_set_budget(64u * 1024u);
    uint64_t writes = rd.writes;
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/copy", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (int i = 0; i < 256; i++) {
        size_t n = 0;
        CHECK_EQ(fs_write(&f, big, 4096, &n), FS_OK);
        CHECK_EQ(n, 4096);
    }
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK(commits() <= 8);
    CHECK(rd.writes - writes <= 400);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

static void many_files(void);
static void hold_blocks(unsigned held, bool odd);
static void sync_groups_only(void);

// And with more in the group: blocks that other calls changed, and two files written in turn, 4 KB
// or 32 KB at a time (#1536, #1544). When a write asked for 44 KB at its start, a group of four
// blocks was committed before each one: 248 commits for the 256 writes of two files.
TEST(writes_join_a_group_that_holds_blocks) {
    setup();
    fill_big();
    many_files();
    static const struct { unsigned files, held, len, most; } w[] = {
        {1, 1, 4096, 8}, {1, 2, 4096, 8}, {2, 0, 4096, 8}, {2, 0, 32768, 8}, {2, 1, 4096, 8},
    };
    for (unsigned k = 0; k < sizeof w / sizeof w[0]; k++) {
        sync_groups_only();
        fs_file_t f[2];
        size_t n;
        for (unsigned i = 0; i < w[k].files; i++)
            CHECK_EQ(fs_open(&f[i], &FS_USER, i ? "/two" : "/one", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ext4_mem_set_budget(64u * 1024u);
        uint32_t before = commits();
        for (unsigned at = 0; at < sizeof big; at += w[k].len) {
            if (at % (128u << 10) == 0)
                hold_blocks(w[k].held, at / (128u << 10) & 1);
            for (unsigned i = 0; i < w[k].files; i++) {
                CHECK_EQ(fs_write(&f[i], big + at, w[k].len, &n), FS_OK);
                CHECK_EQ(n, w[k].len);
            }
        }
        CHECK_EQ(fs_sync_all(), FS_OK);
        printf("  %u file(s), %u KB at a time, %u more blocks held: %u commits\n", w[k].files,
               w[k].len / 1024, w[k].held, (unsigned)(commits() - before));
        CHECK(commits() - before <= w[k].most);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(0);
        for (unsigned i = 0; i < w[k].files; i++) {
            CHECK_EQ(fs_close(&f[i]), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, i ? "/two" : "/one"), FS_OK);
        }
        run_background();
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The settings at their ends, under the Pico 2 W's budget: each limit still bounds what a cut can
// lose, which is what the group holds when a call returns. Two files in turn, 4 KB at a time.
TEST(small_writes_keep_to_the_groups_settings) {
    static const struct { const char *name; fs_ext4_group_t g; } w[] = {
        {"the default", {FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS, 8}},
        {"16 KB", {FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB_MIN, FS_EXT4_GROUP_MS, 8}},
        {"4 blocks", {FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS,
                      FS_EXT4_GROUP_BLOCKS_MIN}},
        {"the largest", {FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB_MAX, FS_EXT4_GROUP_MS_MAX,
                         FS_EXT4_GROUP_BLOCKS_MAX}},
        {"100 ms", {FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS_MIN, 8}},
        {"close", {FS_EXT4_GROUP_CLOSE, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS, 8}},
        {"off", {FS_EXT4_GROUP_OFF, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS, 8}},
    };
    setup();
    fill_big();
    for (unsigned k = 0; k < sizeof w / sizeof w[0]; k++) {
        const fs_ext4_group_t *g = &w[k].g;
        fs_ext4_group_set(g);
        ext4_mem_set_budget(64u * 1024u);
        fs_file_t f[2];
        for (unsigned i = 0; i < 2; i++)
            CHECK_EQ(fs_open(&f[i], &FS_USER, i ? "/two" : "/one", FS_O_WRITE | FS_O_CREATE),
                     FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        uint64_t writes = rd.writes;
        uint32_t before = commits(), seen = before, held = 0, most = 0, opened = 0, oldest = 0;
        bool open = false;
        for (unsigned at = 0; at < sizeof big; at += 4096)
            for (unsigned i = 0; i < 2; i++) {
                size_t n;
                bool more;
                if (!open) {
                    opened = ticks_now;
                    held = 0;
                }
                CHECK_EQ(fs_write(&f[i], big + at, 4096, &n), FS_OK);
                if (commits() != seen) {        // before this write, or with it at a limit
                    opened = ticks_now;
                    held = 0;
                }
                seen = commits();
                open = ext4_trans_group_blocks("/") >= 0;
                held = open ? held + 4096 : 0;
                most = held > most ? held : most;
                CHECK(ext4_trans_group_blocks("/") < (int)g->blocks);
                if (g->mode == FS_EXT4_GROUP_OFF)
                    CHECK(!open);               // each write by itself, as it returns
                ticks_now += 7;
                CHECK_EQ(fs_background(&more), FS_OK);
                seen = commits();
                open = ext4_trans_group_blocks("/") >= 0;
                if (open && ticks_now - opened > oldest)
                    oldest = ticks_now - opened;
            }
        printf("  %s: %u commits of groups, %u card writes; at most %u KB, %u ms not committed\n",
               w[k].name, (unsigned)(commits() - before), (unsigned)(rd.writes - writes),
               (unsigned)most / 1024, (unsigned)oldest);
        CHECK(most < g->kb * 1024);
        CHECK(oldest <= g->ms);
        CHECK_EQ(fs_close(&f[0]), FS_OK);
        CHECK_EQ(fs_close(&f[1]), FS_OK);
        if (g->mode == FS_EXT4_GROUP_CLOSE)
            CHECK(ext4_trans_group_blocks("/") < 0);
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(0);
        CHECK_EQ(fs_remove(&FS_USER, "/one"), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/two"), FS_OK);
        run_background();
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// Every call that joins a group has room for itself in the Pico 2 W's 64 KB, whatever it holds
// when it asks: none is refused, with grouping on or off. (An rmdir holds two blocks by then, and
// at 58 KB was refused every time.)
static void joining_calls_have_room(fs_ext4_group_mode_t mode) {
    setup_grouped(mode, 256, 8);
    fill_big();
    ext4_mem_set_budget(64u * 1024u);
    fs_file_t f;
    size_t n;
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/e"), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_USER, "/d/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&f, big, 4096, &n), FS_OK);
    CHECK_EQ(fs_write(&f, big, 100000, &n), FS_OK);
    CHECK_EQ(fs_seek(&f, 150000), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_USER, "/d/f", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/f", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_times(&FS_ROOT, "/d/f", fs_time_s(1600000000)), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/d/f", "/d/g", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/d/e", "/h", 0), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/h"), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/d/g"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/d"), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

TEST(no_joining_call_is_refused_under_the_boards_budget) {
    joining_calls_have_room(FS_EXT4_GROUP_SYNC);
    joining_calls_have_room(FS_EXT4_GROUP_OFF);
}

// A card of `bytes` in place of the usual one, mounted, grouping off; the usual one's for
// large_card_done().
static ramdisk_t card_of(uint64_t bytes) {
    setup();
    fill_big();
    fs_unmount();
    ramdisk_t small = rd;
    if (!ramdisk_open(&rd, bytes))
        exit(1);
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_or_die();
    return small;
}

// One of five block groups.
static ramdisk_t large_card(void) {
    return card_of(LARGE_BYTES);
}

static void large_card_done(ramdisk_t small) {
    ramdisk_close(&rd);
    rd = small;
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
}

// A file with a piece in each of five block groups, removed on the Pico 2 W's budget while a group
// holds other changes: its blocks' bitmaps, one a group, are all changed in one transaction, 48.5
// KB. With 40 KB set aside for a delete the card went read-only.
TEST(a_spread_file_is_removed_under_the_boards_budget) {
    ramdisk_t small = large_card();
    char path[32];
    fs_file_t log, fill;
    size_t n;
    CHECK_EQ(fs_open(&log, &FS_USER, "/log", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (int k = 0; k < 5; k++) {
        CHECK_EQ(fs_write(&log, big, 64u << 10, &n), FS_OK);
        snprintf(path, sizeof path, "/filler%d", k);
        CHECK_EQ(fs_open(&fill, &FS_USER, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
        for (int i = 0; i < 236 && k < 4; i++)
            CHECK_EQ(fs_write(&fill, big, sizeof big, &n), FS_OK);
        CHECK_EQ(fs_close(&fill), FS_OK);
    }
    CHECK_EQ(fs_close(&log), FS_OK);
    for (int i = 0; i < 48; i++) {
        snprintf(path, sizeof path, "/s%03d", i);
        CHECK_EQ(write_file(path, "x", 1), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_SYNC, 256, FS_EXT4_GROUP_MS, 8 });
    ext4_mem_set_budget(64u * 1024u);
    for (int i = 0; i < 48; i += 16) {      // an inode table block each
        snprintf(path, sizeof path, "/s%03d", i);
        CHECK_EQ(fs_set_mode(&FS_USER, path, 0600), FS_OK);
    }
    heap_just_has(FS_EXT4_RESERVE_JOIN);
    CHECK_EQ(fs_remove(&FS_USER, "/log"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    heap_has_all();
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// Where new blocks go while `scatter` is set: each into a block group picked at random, as on a
// card that has been in use for long. The linker sends lwext4's calls here (tests/CMakeLists.txt).
static bool scatter;
static unsigned alloc_fails_at;     // the nth allocation from here finds no block (0: none)
static bool alloc_failed;
static uint32_t scatter_rand;
static uint32_t scatter_apart;      // not 0: each in another block of descriptors than the last
int __real_ext4_balloc_alloc_block(struct ext4_inode_ref *ref, ext4_fsblk_t goal,
                                   ext4_fsblk_t *block);
int __wrap_ext4_balloc_alloc_block(struct ext4_inode_ref *ref, ext4_fsblk_t goal,
                                   ext4_fsblk_t *block);
int __wrap_ext4_balloc_alloc_block(struct ext4_inode_ref *ref, ext4_fsblk_t goal,
                                   ext4_fsblk_t *block) {
    if (alloc_fails_at && !--alloc_fails_at) {
        alloc_failed = true;
        return ENOSPC;
    }
    if (scatter) {
        uint32_t per = ext4_get32(&ref->fs->sb, blocks_per_group);
        uint32_t groups = (uint32_t)(ext4_sb_get_blocks_cnt(&ref->fs->sb) / per);
        scatter_rand = scatter_rand * 1103515245u + 12345u;
        goal = (ext4_fsblk_t)((scatter_rand >> 16) % groups) * per + 3000 +
               (scatter_rand >> 8) % (per / 2);
        if (scatter_apart)                  // 129 groups on: 128 share a block of descriptors
            goal = (ext4_fsblk_t)(++scatter_apart * 129 % groups) * per + 3000 +
                   (scatter_rand >> 8) % (per / 2);
    }
    return __real_ext4_balloc_alloc_block(ref, goal, block);
}

// `path`, `blocks` long, each block in a group of its own choosing.
static void write_scattered(const char *path, unsigned blocks) {
    fs_file_t f;
    size_t n;
    CHECK_EQ(fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    scatter = true;
    for (unsigned i = 0; i < blocks; i++)
        CHECK_EQ(fs_write(&f, big + (i % 64) * 512, 4096, &n), FS_OK);
    scatter = false;
    CHECK_EQ(fs_close(&f), FS_OK);
}

// The calls that free a scattered file's or directory's blocks, on a card of eight block groups
// and the Pico 2 W's budget: the bitmap of each group is a block of the transaction, so that one
// of a megabyte's blocks took over 64 KB and left the card read-only (#1513). The larger file's
// extent tree is two deep: its last steps free blocks of the tree too.
TEST(scattered_blocks_are_freed_under_the_boards_budget) {
    ramdisk_t small = card_of(GROUPS8_BYTES);
    static const unsigned blocks[] = { 40, 1500 };
    char path[64];
    fs_file_t f;
    for (uint32_t seed = 1; seed <= 6; seed++) {
        scatter_rand = seed;
        for (unsigned k = 0; k < sizeof blocks / sizeof blocks[0]; k++) {
            write_scattered("/rm", blocks[k]);
            write_scattered("/empty", blocks[k]);
            write_scattered("/old", blocks[k]);
            CHECK_EQ(write_file("/new", "new", 3), FS_OK);
            write_scattered("/cut", 200);
            CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
            scatter = true;
            for (int i = 0; i < 700; i++) {
                snprintf(path, sizeof path, "/dir/a-name-as-long-as-a-message's-%03d", i);
                CHECK_EQ(write_file(path, "", 0), FS_OK);
            }
            scatter = false;
            for (int i = 0; i < 700; i++) {
                snprintf(path, sizeof path, "/dir/a-name-as-long-as-a-message's-%03d", i);
                CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
            }
            CHECK_EQ(fs_sync_all(), FS_OK);
            ext4_mem_set_budget(64u * 1024u);
            CHECK_EQ(fs_remove(&FS_USER, "/rm"), FS_OK);
            CHECK_EQ(fs_open(&f, &FS_USER, "/empty", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
            CHECK_EQ(fs_size(&f), 0);
            CHECK_EQ(fs_close(&f), FS_OK);
            CHECK_EQ(fs_rename(&FS_USER, "/new", "/old", FS_RENAME_REPLACE), FS_OK);
            CHECK_EQ(fs_open(&f, &FS_USER, "/cut", FS_O_READ | FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_seek(&f, 5000), FS_OK);
            CHECK_EQ(fs_truncate(&f), FS_OK);
            CHECK_EQ(fs_size(&f), 5000);
            CHECK_EQ(fs_close(&f), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/dir"), FS_OK);
            CHECK(run_background() > 0);
            CHECK_EQ(fs_ext4_removal_refused(), 0);
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            CHECK(!exists("/rm") && !exists("/dir"));
            ext4_mem_set_budget(0);
            CHECK_EQ(fs_remove(&FS_USER, "/empty"), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/old"), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/cut"), FS_OK);
        }
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// /dir, empty, its blocks as many as `names` long names took, each in a group of its own choosing.
static void empty_scattered_dir(unsigned names) {
    char path[64];
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
    for (int gone = 0; gone <= 1; gone++) {
        scatter = !gone;
        for (unsigned i = 0; i < names; i++) {
            snprintf(path, sizeof path, "/dir/a-name-as-long-as-a-message's-%05u", i);
            CHECK_EQ(gone ? fs_remove(&FS_USER, path) : write_file(path, "", 0), FS_OK);
        }
    }
    scatter = false;
    CHECK_EQ(fs_sync_all(), FS_OK);
}

// A directory of thousands of names once, emptied and removed, with grouping and without: it is
// moved to the removal directory in one transaction and shortened there (#1513), also after a
// power cut or a refusal between two steps, and its name can be used again at once.
TEST(a_large_scattered_directory_is_removed_under_the_boards_budget) {
    ramdisk_t small = card_of(GROUPS8_BYTES);
    scatter_rand = 1;
    for (int grouped = 0; grouped <= 1; grouped++)
        for (int cut = 0; cut <= 1; cut++) {
            fs_ext4_group_set(&(fs_ext4_group_t){ grouped ? FS_EXT4_GROUP_SYNC : FS_EXT4_GROUP_OFF,
                                                  256, FS_EXT4_GROUP_MS, 8 });
            fs_ext4_check_names = cut;          // once without: a remembered /dir would show here
            empty_scattered_dir(5000);
            fs_stat_t st;
            CHECK_EQ(fs_stat(&FS_USER, "/dir", &st), FS_OK);
            ext4_mem_set_budget(64u * 1024u);
            CHECK_EQ(fs_remove(&FS_USER, "/dir"), FS_OK);
            CHECK(!exists("/dir"));
            CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
            CHECK_EQ(write_file("/dir/new", "x", 1), FS_OK);
            if (cut) {
                bool more = false;
                CHECK_EQ(fs_background(&more), FS_OK);
                CHECK(more);
                ext4_mem_set_budget(1);
                CHECK_EQ(fs_background(&more), FS_NOMEM);
                ext4_mem_set_budget(0);
                fs_unmount();
                CHECK_EQ(fsck(), 0);
                mount_or_die();
                ext4_mem_set_budget(64u * 1024u);
            }
            CHECK(run_background() > 5);
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            CHECK(exists("/dir/new"));
            CHECK_EQ(fs_remove(&FS_USER, "/dir/new"), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/dir"), FS_OK);
            ext4_mem_set_budget(0);
            struct ext4_inode_ref ref;          // and the old one is gone
            CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
            CHECK_EQ(ext4_inode_get_links_cnt(ref.inode), 0);
            CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
            fs_unmount();
            CHECK_EQ(fsck(), 0);
            mount_or_die();
        }
    fs_ext4_check_names = true;
    large_card_done(small);
}

// `flag` set on or cleared from directory `ino`, as another system could.
static void dir_flag(uint32_t ino, uint32_t flag, bool on) {
    struct ext4_inode_ref ref;                  // outside the journal, then written at once
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), ino, &ref), EOK);
    if (on)
        ext4_inode_set_flag(ref.inode, flag);
    else
        ext4_inode_clear_flag(ref.inode, flag);
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_cache_flush("/"), EOK);
}

// A directory its flags keep from being changed isn't removed or queued, small or large; one that
// got such a flag in the removal directory stays there and holds nothing up, whatever the mount.
TEST(a_directory_whose_flags_forbid_it_is_not_removed) {
    ramdisk_t small = card_of(GROUPS8_BYTES);
    fs_stat_t st;
    CHECK_EQ(fs_mkdir(&FS_USER, "/small"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/small", &st), FS_OK);
    dir_flag(st.id.ino, EXT4_INODE_FLAG_IMMUTABLE, true);
    CHECK_EQ(fs_remove(&FS_USER, "/small"), FS_ACCES);
    CHECK(exists("/small"));
    scatter_rand = 1;
    empty_scattered_dir(1500);
    CHECK_EQ(fs_stat(&FS_USER, "/dir", &st), FS_OK);
    dir_flag(st.id.ino, EXT4_INODE_FLAG_APPEND, true);
    CHECK_EQ(fs_remove(&FS_USER, "/dir"), FS_ACCES);
    CHECK(exists("/dir"));
    dir_flag(st.id.ino, EXT4_INODE_FLAG_APPEND, false);
    CHECK_EQ(fs_remove(&FS_USER, "/dir"), FS_OK);
    dir_flag(st.id.ino, EXT4_INODE_FLAG_IMMUTABLE, true);
    for (int mounts = 0; mounts < 2; mounts++) {
        write_scattered("/file", 40);
        CHECK_EQ(fs_remove(&FS_USER, "/file"), FS_OK);
        CHECK(run_background() > 0);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
        mount_or_die();
    }
    dir_flag(st.id.ino, EXT4_INODE_FLAG_IMMUTABLE, false);
    CHECK(run_background() > 0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// Blocks `from` to `to` of `path`, one extent, freed and its size kept: a sparse file, as other
// systems make. A range inside an extent lwext4 only unmaps, so its blocks are freed here.
static void punch(const char *path, uint32_t from, uint32_t to) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    ext4_fsblk_t block = 0;
    CHECK_EQ(ext4_fs_get_inode_dblk_idx(&ref, from, &block, true), EOK);
    CHECK_EQ(ext4_extent_remove_space(&ref, from, to), EOK);
    if (from)
        CHECK_EQ(ext4_balloc_free_blocks(&ref, block, to - from + 1), EOK);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_cache_flush("/"), EOK);         // outside a transaction: straight to the card
}

// Sparse files removed, emptied and cut where a step ends in a hole or the file starts with one:
// lwext4 freed nothing from a cut that began in a hole, so that the blocks past it leaked, or the
// removal's next step took them for damage and the card went read-only.
TEST(sparse_files_are_removed_whole) {
    static const struct { uint32_t size, from, to; } holes[] = {
        { 701, 100, 599 }, { 701, 0, 9 }, { 701, 300, 500 }, { 20, 0, 9 }, { 20, 5, 9 },
    };
    fs_file_t f;
    for (unsigned k = 0; k < sizeof holes / sizeof holes[0]; k++)
        for (int how = 0; how <= 2; how++) {
            if (how == 2 && holes[k].size - holes[k].to > FS_EXT4_STEP / 4096)
                continue;                       // refused: more than a megabyte
            setup();
            memset(mb3, 0x5A, sizeof mb3);
            CHECK_EQ(write_file("/s", mb3, holes[k].size * 4096u), FS_OK);
            CHECK_EQ(fs_sync_all(), FS_OK);
            punch("/s", holes[k].from, holes[k].to);
            if (how == 0) {
                CHECK_EQ(fs_remove(&FS_USER, "/s"), FS_OK);
            } else if (how == 1) {
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
                CHECK_EQ(fs_close(&f), FS_OK);
            } else {                            // a cut that starts in the hole
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_READ | FS_O_WRITE), FS_OK);
                CHECK_EQ(fs_seek(&f, holes[k].to * 4096u), FS_OK);
                CHECK_EQ(fs_truncate(&f), FS_OK);
                CHECK_EQ(fs_size(&f), holes[k].to * 4096u);
                CHECK_EQ(fs_close(&f), FS_OK);
            }
            run_background();
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
}


// The kinds of /s in the test below: blocks 1 to 5 of its eight are a hole or an unwritten extent
// (allocated and not written, as other systems make for a file's coming data). The inode has room
// for four extents: _TREE_FULL has four, so that one more needs a block for the tree, and UNWRITTEN
// three, so that a write in the middle of its extent, which adds two, needs one as well.
enum { HOLE, HOLE_TREE_FULL, UNWRITTEN, UNWRITTEN_TREE_FULL, HOLE_KINDS };

static void make_s(int kind) {
    // The blocks of each piece, apart on the card (a hole makes two of the first).
    static const unsigned lens[HOLE_KINDS][4] = {{8}, {8, 1, 1}, {1, 5, 2}, {1, 5, 2, 1}};
    fs_file_t s, x;
    size_t n;
    CHECK_EQ(fs_open(&s, &FS_USER, "/s", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&x, &FS_USER, "/x", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (unsigned i = 0; i < 4 && lens[kind][i]; i++) {
        CHECK_EQ(fs_write(&s, mb3, lens[kind][i] * 4096, &n), FS_OK);
        CHECK_EQ(fs_write(&x, mb3, 4096, &n), FS_OK);
    }
    CHECK_EQ(fs_close(&s), FS_OK);
    CHECK_EQ(fs_close(&x), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/s", &st), FS_OK);
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    // The tree's root in the inode: a header of 12 bytes, then extents of 12: the first block, the
    // length (over 32768: unwritten), the place on the card.
    if (kind == UNWRITTEN || kind == UNWRITTEN_TREE_FULL) {
        uint8_t *len_at = (uint8_t *)ref.inode->blocks + 12 + 12 + 4;
        uint16_t len;
        memcpy(&len, len_at, 2);
        CHECK_EQ(len, 5u);
        len += 32768;
        memcpy(len_at, &len, 2);
        ref.dirty = true;
    }
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_cache_flush("/"), EOK);
    if (kind == HOLE || kind == HOLE_TREE_FULL)
        punch("/s", 1, 5);
    static const uint16_t pieces[HOLE_KINDS] = {2, 4, 3, 4};
    uint16_t entries;
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    memcpy(&entries, (uint8_t *)ref.inode->blocks + 2, 2);
    CHECK_EQ(entries, pieces[kind]);
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
}

// Writes into blocks 1 to 5 of such a file, with `spare` blocks free on the card (enough, or
// fewer): what fits is written and counted, the rest of the blocks reads as zeros, the card stays
// writable and e2fsck finds nothing.
TEST(a_write_into_a_hole) {
    static const struct { uint32_t at, len; } w[] = {
        {4096 + 100, 50},               // inside a block
        {3 * 4096 + 100, 5},            // inside one in the middle
        {4096, 4096 + 100},             // a whole one and the start of the next
        {4096 + 100, 3 * 4096},         // the end of one, two whole, the start of the fourth
        {4096 + 100, 4 * 4096 - 100},   // to a block's end
        {2 * 4096, 3 * 4096},           // whole blocks
        {3000, 5 * 4096},               // from the block before
        {4 * 4096 + 1, 3 * 4096},       // to the blocks after
    };
    static const int spares[] = {0, 1, 2, 3, 4, 9};
    enum { SIZE = 8 * 4096 };
    static uint8_t want[SIZE], got[SIZE], data[SIZE];
    unsigned cut = 0, whole = 0;
    memset(data, 0xC3, sizeof(data));
    memset(mb3, 0x5A, sizeof(mb3));
    for (int kind = 0; kind < HOLE_KINDS; kind++)
        for (unsigned k = 0; k < sizeof(w) / sizeof(w[0]); k++)
            for (unsigned j = 0; j < sizeof(spares) / sizeof(spares[0]); j++) {
                fs_file_t f;
                size_t put = 0, n = 0;
                int before = test_failures;
                setup();
                make_s(kind);
                memset(want, 0x5A, SIZE);
                memset(want + 4096, 0, 5 * 4096);
                fill_card();                    // the hole's old blocks too
                CHECK_EQ(fs_open(&f, &FS_USER, "/fill", FS_O_READ | FS_O_WRITE), FS_OK);
                CHECK_EQ(fs_seek(&f, fs_size(&f) - (uint64_t)spares[j] * 4096), FS_OK);
                CHECK_EQ(fs_truncate(&f), FS_OK);
                CHECK_EQ(fs_close(&f), FS_OK);
                run_background();
                CHECK_EQ(fs_sync_all(), FS_OK);
                if ((k + j) % 2)
                    sync_groups_only();
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_READ | FS_O_WRITE), FS_OK);
                CHECK_EQ(fs_seek(&f, w[k].at), FS_OK);
                fs_err_t err = fs_write(&f, data, w[k].len, &put);
                if (spares[j] == 9)             // five blocks and the tree's
                    CHECK_EQ(err, FS_OK);
                CHECK(err == FS_OK ? put == w[k].len : err == FS_NOSPC && put < w[k].len);
                err == FS_OK ? whole++ : cut++;
                CHECK_EQ(fs_tell(&f), w[k].at + put);
                memcpy(want + w[k].at, data, put);
                CHECK_EQ(fs_sync_all(), FS_OK);
                CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
                CHECK_EQ(fs_close(&f), FS_OK);
                fs_unmount();
                CHECK_EQ(fsck(), 0);
                mount_or_die();
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_READ), FS_OK);
                CHECK_EQ(fs_read(&f, got, SIZE, &n), FS_OK);
                CHECK_EQ(n, (size_t)SIZE);
                CHECK(!memcmp(got, want, SIZE));
                CHECK_EQ(fs_close(&f), FS_OK);
                if (test_failures != before)
                    printf("  kind %d, %u bytes at %u, %d blocks free: %s, %zu written\n", kind,
                           (unsigned)w[k].len, (unsigned)w[k].at, spares[j], fs_strerror(err), put);
            }
    printf("  %u writes whole, %u cut short by the full card\n", whole, cut);
    CHECK(whole > 0 && cut > 0);
}

// An allocation that finds no block though the card's count says there is one (a damaged count), at
// each allocation of a write: the card may go read-only, and after a mount e2fsck finds nothing,
// and the file has what was written or zeros, nothing else.
TEST(a_write_into_a_hole_whose_allocation_fails) {
    static const struct { uint32_t at, len; } w[] = {
        {3 * 4096 + 100, 5}, {3 * 4096, 4096}, {4096 + 100, 3 * 4096}, {4096, 5 * 4096}, {3000, 5000},
    };
    enum { SIZE = 8 * 4096 };
    static uint8_t got[SIZE], data[SIZE];
    unsigned failed = 0;
    memset(data, 0xC3, sizeof(data));
    memset(mb3, 0x5A, sizeof(mb3));
    for (int kind = 0; kind < HOLE_KINDS; kind++)
        for (unsigned k = 0; k < sizeof(w) / sizeof(w[0]); k++)
            for (unsigned nth = 1; nth <= 4; nth++) {
                fs_file_t f;
                size_t put = 0, n = 0;
                int before = test_failures;
                setup();
                make_s(kind);
                if (k % 2)
                    sync_groups_only();
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_READ | FS_O_WRITE), FS_OK);
                CHECK_EQ(fs_seek(&f, w[k].at), FS_OK);
                alloc_fails_at = nth;
                alloc_failed = false;
                fs_err_t err = fs_write(&f, data, w[k].len, &put);
                alloc_fails_at = 0;
                CHECK(err == (alloc_failed ? FS_NOSPC : FS_OK));
                failed += alloc_failed;
                CHECK_EQ(fs_tell(&f), w[k].at + put);
                fs_err_t synced = fs_sync_all();
                bool kept = fs_ext4_read_only() == FS_EXT4_WRITABLE;
                CHECK_EQ(synced == FS_OK, kept);
                fs_close(&f);
                fs_unmount();
                mount_or_die();                 // the journal's replay
                CHECK_EQ(fs_open(&f, &FS_USER, "/s", FS_O_READ), FS_OK);
                CHECK_EQ(fs_read(&f, got, SIZE, &n), FS_OK);
                CHECK_EQ(n, (size_t)SIZE);
                CHECK_EQ(fs_close(&f), FS_OK);
                for (uint32_t b = 0; b < SIZE; b++) {
                    uint8_t old = b >= 4096 && b < 6 * 4096 ? 0 : 0x5A;
                    bool asked = b >= w[k].at && b < w[k].at + w[k].len;
                    bool counted = kept && asked && b < w[k].at + put;
                    // A write that failed may have written over some of what it was asked to.
                    bool right = (got[b] == old && !counted) || (got[b] == 0xC3 && asked);
                    if (!right) {
                        CHECK(!"the file has a byte that was never written to it");
                        break;
                    }
                }
                fs_unmount();
                CHECK_EQ(fsck(), 0);
                if (test_failures != before)
                    printf("  kind %d, %u bytes at %u, allocation %u: %s, %zu written, %s\n", kind,
                           (unsigned)w[k].len, (unsigned)w[k].at, nth, fs_strerror(err), put,
                           kept ? "writable" : "read-only");
            }
    printf("  %u writes with an allocation that failed\n", failed);
    CHECK(failed > 20);
}

// A hole of a file without extents (from a card another system converted) isn't filled: refused
// with nothing changed; appending to the file goes on.
TEST(a_hole_without_extents_is_refused) {
    setup();
    CHECK_EQ(write_file("/m", mb3, 8192), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    punch("/m", 0, 1);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/m", &st), FS_OK);
    struct ext4_inode_ref ref;
    CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), st.id.ino, &ref), EOK);
    ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_EXTENTS);
    memset(ref.inode->blocks, 0, sizeof(ref.inode->blocks));
    ref.dirty = true;
    CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    CHECK_EQ(ext4_cache_flush("/"), EOK);
    static uint8_t block0[4096];
    memcpy(block0, rd.image, sizeof(block0));
    static const struct { uint32_t at, len; } w[] = {{4096 + 100, 5}, {0, 4096}, {0, 5}, {0, 8192}};
    fs_file_t f;
    size_t put;
    CHECK_EQ(fs_open(&f, &FS_USER, "/m", FS_O_READ | FS_O_WRITE), FS_OK);
    for (unsigned k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        put = 1;
        CHECK_EQ(fs_seek(&f, w[k].at), FS_OK);
        CHECK_EQ(fs_write(&f, mb3, w[k].len, &put), FS_ACCES);
        CHECK_EQ(put, 0u);
        CHECK_EQ(fs_tell(&f), w[k].at);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        CHECK(!memcmp(block0, rd.image, 1024));         // before the superblock, and its start
        CHECK(!memcmp(block0 + 1024 + 0x38, rd.image + 1024 + 0x38, 2));
        CHECK(!memcmp(block0 + 2048, rd.image + 2048, 2048));
    }
    CHECK_EQ(fs_seek(&f, 8192), FS_OK);
    CHECK_EQ(fs_write(&f, mb3, 5000, &put), FS_OK);
    CHECK_EQ(put, 5000u);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A write of two blocks to a full card whose free blocks are one in each block group, into a file
// of so many extents that their tree is two deep, joining a group of five changed blocks: 39
// KB, and other extent counts take up to 44. At 36 KB the card went read-only.
TEST(a_scattered_write_fits_under_the_boards_budget) {
    ramdisk_t small = large_card();
    char path[32];
    fs_file_t t, u, f;
    size_t n;
    CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    for (int i = 0; i < 1359; i++) {
        CHECK_EQ(fs_write(&t, big, 4096, &n), FS_OK);
        CHECK_EQ(fs_write(&u, big, 4096, &n), FS_OK);
    }
    for (int i = 0; i < 80; i++) {
        snprintf(path, sizeof path, "/s%03d", i);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
    }
    for (int k = 0; k < 5; k++) {
        snprintf(path, sizeof path, "/hole%d", k);
        CHECK_EQ(write_file(path, big, 4096), FS_OK);
        snprintf(path, sizeof path, "/after%d", k);         // keeps the hole one block long
        CHECK_EQ(write_file(path, big, 4096), FS_OK);
        snprintf(path, sizeof path, "/fill%d", k);
        CHECK_EQ(fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
        for (int i = 0; i < 236 && k < 4; i++)
            CHECK_EQ(fs_write(&f, big, sizeof big, &n), FS_OK);
        for (size_t chunk = sizeof big; k == 4 && chunk >= 4096; chunk /= 2)
            while (fs_write(&f, big, chunk, &n) == FS_OK)
                ;
        CHECK_EQ(fs_close(&f), FS_OK);
    }
    for (int k = 0; k < 5; k++) {
        snprintf(path, sizeof path, "/hole%d", k);
        CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_SYNC, 256, FS_EXT4_GROUP_MS, 8 });
    ext4_mem_set_budget(64u * 1024u);
    for (int i = 0; i < 80; i += 16) {
        snprintf(path, sizeof path, "/s%03d", i);
        CHECK_EQ(fs_set_mode(&FS_USER, path, 0600), FS_OK);
    }
    // The heap has what the write asks for when it starts again, the group committed, and no more.
    heap_just_has(FS_EXT4_RESERVE_FIRST + FS_EXT4_RESERVE_AGAIN);
    CHECK_EQ(fs_write(&t, big, 8192, &n), FS_OK);
    CHECK_EQ(n, 8192);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    heap_has_all();
    ext4_mem_set_budget(0);
    CHECK_EQ(fs_close(&t), FS_OK);
    CHECK_EQ(fs_close(&u), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// 160 empty files whose inodes are in ten blocks: a mode changed on every 16th holds a block each.
static void many_files(void) {
    char path[32];
    for (int i = 0; i < 160; i++) {
        snprintf(path, sizeof(path), "/s%03d", i);
        write_file(path, "", 0);
    }
}

// `held` blocks changed in the open group, by the modes of many_files()'s files.
static void hold_blocks(unsigned held, bool odd) {
    char path[32];
    for (unsigned i = 0; i < held; i++) {
        snprintf(path, sizeof(path), "/s%03u", i * 16);
        CHECK_EQ(fs_set_mode(&FS_USER, path, odd ? 0600 : 0640), FS_OK);
    }
}

static void sync_groups_only(void) {
    fs_ext4_group_set(&(fs_ext4_group_t){FS_EXT4_GROUP_SYNC, 256, FS_EXT4_GROUP_MS, 8});
}

// In place of the layer's hook: says yes, and keeps what was held when it was asked.
static size_t room_held[2];
static uint32_t room_tree[2];
static unsigned room_calls;
static bool room_probe(bool first, uint32_t tree) {
    (void)first;
    ext4_cache_trim("/", false);
    ext4_mem_stats_t ms;
    ext4_mem_stats(&ms);
    unsigned k = room_calls++;
    if (k < 2) {
        room_held[k] = ms.now;
        room_tree[k] = tree;
    }
    if (k)
        ext4_mem_reset_peak();
    return true;
}

// FS_EXT4_RESERVE_BLOCK and _TREE (#1537): the most a block of a write takes from the question
// before it to the end of its commit, by the blocks the extent tree grows by, on a card over 16 GB
// with every new block in another block of descriptors than the last. The tree grows at the 5th
// extent (out of the inode), every 340 and at the 1,361st (a second level).
TEST(a_blocks_room_is_what_it_takes) {
    ramdisk_t small = card_of(60ull << 30);
    many_files();
    bool (*real)(bool, uint32_t) = ext4_write_room_hook;
    static const struct { unsigned from, to; } at[] = {{1, 8}, {338, 344}, {1356, 1364}};
    size_t most[2][3] = {{0}};              // [the call's second block][blocks of the tree]
    for (unsigned second = 0; second < 2; second++)
        for (unsigned held = 0; held < 4; held++)
            for (unsigned k = 0; k < sizeof(at) / sizeof(at[0]); k++) {
                sync_groups_only();
                scatter_apart = 0;
                write_scattered("/t", at[k].from + (held & 1));
                fs_file_t t;
                size_t n;
                CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE | FS_O_APPEND),
                         FS_OK);
                for (unsigned b = at[k].from + (held & 1); b < at[k].to; b += 1 + second) {
                    CHECK_EQ(fs_sync_all(), FS_OK);
                    ext4_cache_trim("/", true);
                    ext4_mem_set_budget(1u << 20);
                    hold_blocks(held, b / 2 & 1);
                    scatter_apart = 1;
                    scatter = true;
                    room_calls = 0;
                    ext4_write_room_hook = room_probe;
                    ext4_mem_reset_peak();
                    CHECK_EQ(fs_write(&t, big, 4096 * (1 + second), &n), FS_OK);
                    scatter = false;
                    ext4_write_room_hook = real;
                    CHECK_EQ(fs_sync_all(), FS_OK);
                    ext4_mem_stats_t ms;
                    ext4_mem_stats(&ms);
                    ext4_mem_set_budget(0);
                    CHECK_EQ(room_calls, 1 + second);
                    CHECK(room_tree[second] < 3);
                    size_t took = ms.peak - room_held[second];
                    if (room_tree[second] < 3 && took > most[second][room_tree[second]])
                        most[second][room_tree[second]] = took;
                }
                fs_close(&t);
                CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
                run_background();
            }
    scatter_apart = 0;
    for (unsigned second = 0; second < 2; second++)
        for (unsigned tree = 0; tree < 3; tree++) {
            size_t room = !second && !tree ? FS_EXT4_RESERVE_FIRST
                                           : FS_EXT4_RESERVE_BLOCK + tree * FS_EXT4_RESERVE_TREE;
            printf("  a write's %s block, %u more in the tree: %zu bytes of %zu\n",
                   second ? "second" : "first", tree, most[second][tree], room);
            CHECK(most[second][tree] > 0);
            CHECK(most[second][tree] <= room);
        }
    large_card_done(small);
}

// Writes to a card over 16 GB whose free blocks are scattered, in the Pico 2 W's 64 KB, with a
// group already open (#1537): each goes through, short or long, and the card stays writable. Every
// block changes another bitmap and often another block of descriptors, and at 1,360 extents the
// file's tree gets a second level.
TEST(a_write_to_a_scattered_large_card_leaves_it_writable) {
    ramdisk_t small = card_of(60ull << 30);
    many_files();
    static const struct { unsigned blocks, len, rounds; } w[] = {
        {1360, 4096, 40}, {1359, 8192, 16}, {1350, 65536, 8}, {30, 65536, 8}, {30, 32768, 8},
    };
    for (unsigned k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        unsigned read_only = 0, refused = 0;
        size_t peak = 0;
        for (unsigned r = 0; r < w[k].rounds; r++) {
            fs_file_t t;
            size_t n = 0;
            scatter_rand = 78 + r * 1010;
            write_scattered("/t", w[k].blocks);
            CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE | FS_O_APPEND), FS_OK);
            CHECK_EQ(fs_sync_all(), FS_OK);
            sync_groups_only();
            ext4_mem_set_budget(64u * 1024u);
            hold_blocks(1 + r % 4, r / 4 & 1);
            ext4_mem_reset_peak();
            scatter = true;
            fs_err_t e = fs_write(&t, big, w[k].len, &n);
            scatter = false;
            fs_err_t synced = fs_sync_all();
            ext4_mem_stats_t ms;
            ext4_mem_stats(&ms);
            if (ms.peak > peak)
                peak = ms.peak;
            ext4_mem_set_budget(0);
            fs_close(&t);
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
                read_only++;
                fs_unmount();
                mount_or_die();
            } else if (e != FS_OK || synced != FS_OK || n != w[k].len) {
                refused++;
            }
            CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
            run_background();
        }
        printf("  %u bytes after %u scattered blocks: %u of %u left it read-only, %u refused, peak "
               "%zu\n", w[k].len, w[k].blocks, read_only, w[k].rounds, refused, peak);
        CHECK_EQ(read_only, 0u);
        CHECK_EQ(refused, 0u);
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// The first new block of a write that begins in a block the file has already (an unaligned append,
// an overwrite that goes on past the end): it needs what any first block does, though the write has
// changed something by then. On a card over 16 GB with its free blocks scattered, a file whose tree
// has just got its second level (1,361 pieces), `held` blocks in the open group, and the board's
// 64 KB or `more` than what is held: written or refused, the card stays writable.
static void first_new_after_old(unsigned held, size_t more, bool aligned, unsigned *refused,
                                unsigned *read_only) {
    fs_file_t t;
    size_t n = 0;
    fs_ext4_group_set(&(fs_ext4_group_t){FS_EXT4_GROUP_OFF, 256, FS_EXT4_GROUP_MS, 8});
    scatter_apart = 0;
    scatter_rand = 78;
    write_scattered("/t", 1361);
    CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&t, 1361u * 4096), FS_OK);
    CHECK_EQ(fs_write(&t, big, 100, &n), FS_OK);
    if (aligned)
        CHECK_EQ(fs_seek(&t, 1361u * 4096), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    sync_groups_only();
    ext4_cache_trim("/", true);
    ext4_mem_set_budget(1u << 20);
    hold_blocks(held, false);
    ext4_mem_stats_t ms;
    ext4_mem_stats(&ms);
    ext4_mem_set_budget(more ? ms.now + more : 64u * 1024u);
    scatter_apart = 1;
    scatter = true;
    uint64_t at = fs_tell(&t);
    fs_err_t err = fs_write(&t, big, aligned ? 8192 : 4096, &n);
    scatter = false;
    scatter_apart = 0;
    CHECK_EQ(fs_tell(&t), at + n);
    fs_err_t synced = fs_sync_all();
    ext4_mem_set_budget(0);
    fs_close(&t);
    if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
        printf("  read-only: %u blocks held, %zu more, %s\n", held, more,
               aligned ? "an overwrite" : "an append");
        ++*read_only;
        fs_unmount();
        mount_or_die();
    } else {
        CHECK(err == FS_OK || (more && err == FS_NOMEM));
        CHECK_EQ(synced, FS_OK);
        *refused += err != FS_OK;
    }
    CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
    run_background();
}

TEST(a_writes_first_new_block_after_an_old_one) {
    ramdisk_t small = card_of(60ull << 30);
    many_files();
    unsigned refused = 0, read_only = 0;
    first_new_after_old(7, 0, false, &refused, &read_only);
    first_new_after_old(7, 24u * 1024u, false, &refused, &read_only);
    first_new_after_old(7, 0, true, &refused, &read_only);
    printf("  %u refused, %u left the card read-only\n", refused, read_only);
    CHECK_EQ(read_only, 0u);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// A write whose block the budget has no room for ends with FS_NOMEM and what was written before it,
// the card writable and the file whole (#1537); with the room back the rest goes through.
TEST(a_write_without_the_room_for_a_block_is_refused) {
    ramdisk_t small = card_of(60ull << 30);
    for (unsigned before = 0; before < 4; before += 3) {    // blocks until the tree is full
        fs_file_t t;
        size_t n = 1, put;
        scatter_rand = 5;
        write_scattered("/t", 1360 - before);
        CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE | FS_O_APPEND), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        sync_groups_only();
        ext4_mem_set_budget(52u * 1024u);   // FS_EXT4_RESERVE_WRITE fits; two blocks of tree don't
        scatter = true;
        CHECK_EQ(fs_write(&t, big, 8 * 4096, &n), FS_NOMEM);
        put = n;                            // the room is asked for from one extent before
        CHECK(before ? put == 2 * 4096 || put == 3 * 4096 : put == 0);
        CHECK_EQ(fs_size(&t), (1360u - before) * 4096 + put);
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(64u * 1024u);
        CHECK_EQ(fs_write(&t, big + put, 8 * 4096 - put, &n), FS_OK);
        CHECK_EQ(put + n, 8u * 4096);
        scatter = false;
        CHECK_EQ(fs_close(&t), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ext4_mem_set_budget(0);
        CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
        run_background();
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// The same for a write that starts inside the file's last block: that part is written, and counts,
// though the first whole block after it is refused.
TEST(a_write_from_inside_a_block_keeps_that_part) {
    ramdisk_t small = card_of(60ull << 30);
    for (int grouped = 0; grouped < 2; grouped++) {
        fs_file_t t;
        size_t n = 0, put;
        scatter_rand = 5;
        write_scattered("/t", 1360);
        CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE | FS_O_APPEND), FS_OK);
        CHECK_EQ(fs_write(&t, big, 100, &n), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        if (grouped)
            sync_groups_only();
        ext4_mem_set_budget(52u * 1024u);
        scatter = true;
        CHECK_EQ(fs_write(&t, big + 100, 32768, &put), FS_NOMEM);
        CHECK_EQ(put, 4096u - 100);
        CHECK_EQ(fs_size(&t), 1361u * 4096);
        CHECK_EQ(fs_tell(&t), 1361u * 4096);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(64u * 1024u);
        CHECK_EQ(fs_write(&t, big + 100 + put, 32768 - put, &n), FS_OK);
        scatter = false;
        CHECK_EQ(fs_close(&t), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ext4_mem_set_budget(0);
        static char back[32768 + 100];
        CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_READ), FS_OK);
        CHECK_EQ(fs_seek(&t, 1360u * 4096), FS_OK);
        CHECK_EQ(fs_read(&t, back, sizeof(back), &n), FS_OK);
        CHECK_EQ(n, sizeof(back));
        CHECK(!memcmp(back, big, sizeof(back)));
        CHECK_EQ(fs_close(&t), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
        run_background();
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// Long scattered writes until the card is full, in 64 KB: the last says so, and the card stays
// writable.
TEST(long_writes_fill_a_scattered_card) {
    ramdisk_t small = card_of(512u << 20);
    sync_groups_only();
    fs_file_t t;
    CHECK_EQ(fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE), FS_OK);
    ext4_mem_set_budget(64u * 1024u);
    scatter = true;
    fs_err_t e = FS_OK;
    size_t n = 0;
    uint64_t total = 0;
    while (e == FS_OK && total < 4ull << 30) {
        e = fs_write(&t, big, 65536, &n);
        total += n;
    }
    scatter = false;
    CHECK_EQ(e, FS_NOSPC);
    CHECK_EQ(fs_size(&t), total);
    CHECK_EQ(fs_close(&t), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_remove(&FS_USER, "/t"), FS_OK);
    ext4_mem_set_budget(0);
    for (bool more = true; more;)           // some 130,000 pieces: past run_background()'s limit
        CHECK_EQ(fs_background(&more), FS_OK);
    write_file("/after", "x", 1);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// decision 32's sweep again with calls that join: every allocation of each call and of the
// sync after it failed in turn, with the preparation's own changes still in the open group. None
// leaves the card read-only: the commit's memory is held before it begins (#1662).
TEST(grouped_allocation_failures) {
    unsigned cases = 0, read_only = 0;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        setup_default();
        ops[i].prep();
        uint64_t before = ramdisk_allocs;
        CHECK_EQ(ops[i].run(), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        uint64_t allocs = ramdisk_allocs - before;
        for (uint64_t k = 1; k <= allocs; k++) {
            setup_default();
            ops[i].prep();
            ramdisk_alloc_fail_at = ramdisk_allocs + k;
            fs_err_t err = ops[i].run();
            if (err == FS_OK)
                err = fs_sync_all();
            ramdisk_alloc_fail_at = 0;
            cases++;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE || (err != FS_OK && err != FS_NOMEM)) {
                fprintf(stderr, "%s, allocation %llu: %s, read-only %d\n", ops[i].name,
                        (unsigned long long)k, fs_strerror(err), (int)fs_ext4_read_only());
                read_only++;
            }
            CHECK_EQ(fs_mkdir(&FS_USER, "/after"), FS_OK);
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
    }
    printf("  grouped allocation failures: %u cases\n", cases);
    CHECK_EQ(read_only, 0u);
}

// The same with the memory of a board without PSRAM, in a call that finds a group open: the group's
// files are there afterwards.
static void small_open_group(void) {
    CHECK_EQ(fs_sync_all(), FS_OK);
    ext4_mem_set_budget(64u * 1024u);
    for (char *q = (char[]){ "/pre0" }; q[4] < '3'; q[4]++) {
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_USER, q, FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
    }
}
TEST(small_grouped_failures) {
    unsigned cases = 0, read_only = 0;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        setup_default();
        ops[i].prep();
        small_open_group();
        uint64_t before = ramdisk_allocs;
        CHECK_EQ(ops[i].run(), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        uint64_t allocs = ramdisk_allocs - before;
        ext4_mem_set_budget(0);
        for (uint64_t k = 1; k <= allocs; k++) {
            setup_default();
            ops[i].prep();
            small_open_group();
            ramdisk_alloc_fail_at = ramdisk_allocs + k;
            fs_err_t err = ops[i].run();
            if (err == FS_OK)
                err = fs_sync_all();
            ramdisk_alloc_fail_at = 0;
            cases++;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE || (err != FS_OK && err != FS_NOMEM)) {
                fprintf(stderr, "%s, allocation %llu: %s, read-only %d\n", ops[i].name,
                        (unsigned long long)k, fs_strerror(err), (int)fs_ext4_read_only());
                read_only++;
            }
            ext4_mem_set_budget(0);
            fs_stat_t st;
            for (char *q = (char[]){ "/pre0" }; q[4] < '3'; q[4]++)
                CHECK_EQ(fs_stat(&FS_USER, q, &st), FS_OK);
            CHECK_EQ(fs_mkdir(&FS_USER, "/after"), FS_OK);
            fs_unmount();
            CHECK_EQ(fsck(), 0);
        }
    }
    printf("  small grouped allocation failures: %u cases\n", cases);
    CHECK_EQ(read_only, 0u);
}

// --- a soak's mix under the board's budget --------------------------------------------------

// The permissions soak that put dev-1 (a 64 KB budget, writes grouped at 8 blocks) read-only: a
// mkdir four directories deep, in a group that had four blocks of changes, took the memory the
// group's commit needed, and the commit failed (ENOMEM from a journal block), which sets the
// device's write_error. The mix is the soak's: files made, written, appended to, copied, moved,
// removed and given another mode and owner, directories nested four deep, and an append now and
// then as cron's. A call the budget can't hold is refused (FS_NOMEM) or the group is committed
// early: the card is never read-only, whatever the mix (decision 33).
typedef struct {
    uint32_t rnd;
    char dirs[64][96], files[256][96];
    unsigned nd, nf;
} soak_t;

static uint32_t soak_rand(soak_t *k) {
    k->rnd ^= k->rnd << 13;
    k->rnd ^= k->rnd >> 17;
    k->rnd ^= k->rnd << 5;
    return k->rnd;
}

static fs_err_t soak_write(const char *path, size_t n, bool append) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_ROOT, path, FS_O_WRITE | FS_O_CREATE | (append ? 0 : FS_O_TRUNC));
    if (err != FS_OK)
        return err;
    fs_stat_t st;
    size_t put = 0;
    if (append && (err = fs_stat(&FS_ROOT, path, &st)) == FS_OK)
        err = fs_seek(&f, st.size);
    if (err == FS_OK)
        err = fs_write(&f, big, n, &put);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static fs_err_t soak_copy(const char *from, const char *to) {
    static uint8_t buf[6000];
    fs_file_t in;
    size_t got = 0;
    fs_err_t err = fs_open(&in, &FS_ROOT, from, FS_O_READ);
    if (err != FS_OK)
        return err;
    err = fs_read(&in, buf, sizeof buf, &got);
    fs_close(&in);
    return err != FS_OK ? err : soak_write(to, got, false);
}

static fs_err_t soak_read(const char *path) {
    static uint8_t buf[6000];
    fs_file_t in;
    size_t got = 0;
    fs_err_t err = fs_open(&in, &FS_ROOT, path, FS_O_READ);
    if (err != FS_OK)
        return err;
    err = fs_read(&in, buf, sizeof buf, &got);
    fs_err_t closed = fs_close(&in);
    return err != FS_OK ? err : closed;
}

static fs_err_t soak_list(const char *path) {
    fs_dir_t d;
    fs_stat_t st;
    fs_err_t err = fs_opendir(&d, &FS_ROOT, path);
    for (int n = 0; err == FS_OK && n < 40; n++) {
        err = fs_readdir(&d, &st);
        if (err == FS_OK && !st.name[0])
            break;
    }
    fs_closedir(&d);
    return err;
}

// A file cut in place: a call that doesn't join the group, and commits it first.
static fs_err_t soak_cut(const char *path) {
    fs_file_t f;
    fs_stat_t st;
    fs_err_t err = fs_open(&f, &FS_ROOT, path, FS_O_READ | FS_O_WRITE);
    if (err != FS_OK)
        return err;
    if ((err = fs_stat(&FS_ROOT, path, &st)) == FS_OK && (err = fs_seek(&f, st.size / 2)) == FS_OK)
        err = fs_truncate(&f);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

enum { SOAK_KINDS = 13 };

static fs_err_t soak_call(soak_t *k, unsigned i) {
    char a[200];
    const char *d = k->dirs[soak_rand(k) % k->nd];
    unsigned kind = soak_rand(k) % SOAK_KINDS, n = k->nf ? soak_rand(k) % k->nf : 0;
    fs_err_t err = FS_OK;
    if ((kind == 3 || kind == 4 || kind == 5 || kind == 6 || kind >= 7) && kind != 9 && !k->nf)
        kind = 1;
    switch (kind) {
    case 0:
        snprintf(a, sizeof a, "%s/d%u", d, i);
        if (k->nd < 64 && (err = fs_mkdir(&FS_ROOT, a)) == FS_OK) {
            strcpy(k->dirs[k->nd++], a);
            err = fs_set_owner(&FS_ROOT, a, 1000 + (soak_rand(k) & 1), 1000);
        }
        break;
    case 1:
    case 2:
        snprintf(a, sizeof a, "%s/f%u.txt", d, i);
        if (k->nf < 256 && (err = soak_write(a, soak_rand(k) % 3000, false)) == FS_OK)
            strcpy(k->files[k->nf++], a);
        break;
    case 3:
        err = soak_write(k->files[n], 1 + soak_rand(k) % 600, true);
        break;
    case 4:
        snprintf(a, sizeof a, "%s/c%u.txt", d, i);
        if (k->nf < 256 && (err = soak_copy(k->files[n], a)) == FS_OK)
            strcpy(k->files[k->nf++], a);
        break;
    case 5:
        snprintf(a, sizeof a, "%s/m%u.txt", d, i);
        if ((err = fs_rename(&FS_ROOT, k->files[n], a, 0)) == FS_OK)
            strcpy(k->files[n], a);
        break;
    case 6:
        if ((err = fs_remove(&FS_ROOT, k->files[n])) == FS_OK)
            memmove(k->files[n], k->files[--k->nf], sizeof k->files[0]);
        break;
    case 7:
        err = fs_stat(&FS_ROOT, k->files[n], &(fs_stat_t){ 0 });
        break;
    case 8:
        err = soak_read(k->files[n]);
        break;
    case 9:
        err = soak_list(d);
        break;
    case 10:
        err = soak_write(k->files[n], soak_rand(k) % 3000, false);     // an emptying open too
        break;
    case 11:
        err = soak_cut(k->files[n]);
        break;
    default:
        if ((err = fs_set_mode(&FS_ROOT, k->files[n], soak_rand(k) & 1 ? 0644 : 0600)) == FS_OK)
            err = fs_set_owner(&FS_ROOT, k->files[n], 1000 + (soak_rand(k) & 1), 1000);
        break;
    }
    return err;
}

// Calls refused for the budget must stay rare: the budget is for the work, not against it.
static void soak_mix(size_t budget, uint32_t seed, unsigned calls) {
    static soak_t k;
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    ext4_mem_set_budget(budget);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home/a"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home/a/soak"), FS_OK);
    memset(&k, 0, sizeof k);
    k.rnd = seed;
    k.nd = 1;
    strcpy(k.dirs[0], "/home/a/soak");
    uint32_t commits_before = commits();
    unsigned refused = 0;
    for (unsigned i = 0; i < calls; i++) {
        fs_err_t err = soak_call(&k, i);
        fs_err_t cron = i % 40 == 39 ? soak_write("/home/a/cron.txt", 28, true) : FS_OK;
        if (i % 37 == 36)
            ticks_now += 1100;                  // a group's age: fs_background() commits it
        bool more;
        fs_err_t bg = i % 23 == 22 ? fs_background(&more) : FS_OK;
        fs_err_t sync = i % 61 == 60 ? fs_sync_all() : FS_OK;
        if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
            fprintf(stderr, "soak mix, seed %u, call %u: the card went read-only (%d)\n", seed, i,
                    (int)fs_ext4_read_only());
            CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
            return;
        }
        fs_err_t all[] = { err, cron, bg, sync };
        for (unsigned a = 0; a < 4; a++) {
            if (all[a] == FS_NOMEM)
                refused++;
            else if (all[a] != FS_OK && !(a == 0 && (all[a] == FS_NOENT || all[a] == FS_NOPATH)))
                fprintf(stderr, "soak mix, seed %u, call %u: %s\n", seed, i, fs_strerror(all[a]));
            CHECK(all[a] == FS_OK || all[a] == FS_NOMEM);
        }
    }
    CHECK(refused * 50 <= calls);               // at most 2% refused
    CHECK(commits() > commits_before);
    ext4_mem_set_budget(0);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home/a/after"), FS_OK);       // the card still takes writes
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

TEST(soak_mix_under_the_boards_budget) {
    for (uint32_t seed = 1; seed <= 6; seed++)
        soak_mix(64u * 1024u, seed, 1500);
}

// What a commit takes it gets from the clean blocks of the cache, in each place a group is
// committed: a sync, the commit at the start of a call that doesn't join, an unmount. The
// budget leaves the group's blocks and little else; a stat of every file then fills the cache
// with clean ones that nothing else can use. (Without the cache given back, the commit's
// journal block is refused and the card goes read-only.)
static void fill_cache_clean(void) {
    char path[32];
    fs_stat_t st;
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/f%03d", i);
        CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    }
}

static void fill_cache_clean_of(int n) {
    char path[32];
    fs_stat_t st;
    for (int i = 0; i < n; i++) {
        snprintf(path, sizeof path, "/p%d", i);
        CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    }
}

static void group_with_files(void) {
    setup_default();
    char path[32];
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/f%03d", i);
        CHECK_EQ(write_file(path, "x", 1), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_set_times(&FS_USER, "/f002", fs_time_s(1600000000)), FS_OK);  // a group of one block or two
    CHECK(ext4_trans_group_blocks("/") > 0);
}

// The ways a group is committed: a sync, the commit inside the start of a call that doesn't join
// (a cut in place), the unmount.
static fs_err_t commit_by(int where) {
    if (where == 0)
        return fs_sync_all();
    if (where == 1) {
        fs_file_t f;
        fs_err_t err = fs_open(&f, &FS_USER, "/f001", FS_O_READ | FS_O_WRITE);
        if (err == FS_OK)
            err = fs_seek(&f, 0);
        if (err == FS_OK)
            err = fs_truncate(&f);
        fs_err_t closed = fs_close(&f);
        return err != FS_OK ? err : closed;
    }
    fs_unmount();
    mount_or_die();
    return FS_OK;
}

TEST(commits_get_room_from_the_clean_cache) {
    size_t need = 0;
    for (int where = 0; where < 3; where++) {
        if (!need) {
            // Once with no budget: what a commit takes beyond the group's blocks.
            group_with_files();
            size_t base = held_trimmed();
            ext4_mem_reset_peak();
            CHECK_EQ(fs_sync_all(), FS_OK);
            ext4_mem_stats_t ms;
            ext4_mem_stats(&ms);
            need = ms.peak - base;
            fs_unmount();
        }
        // Then with a budget of that and no more, and the cache full of clean blocks.
        group_with_files();
        size_t base = held_trimmed();
        fill_cache_clean();
        ext4_mem_set_budget(base + need + 512);
        CHECK(held() > base + need + 512);              // the cache holds what the commit needs
        uint32_t before = commits();
        fs_err_t err = commit_by(where);
        // The cut in place starts its own transaction after the commit, which the reserve
        // refuses here: refused, the card still writable.
        CHECK(err == FS_OK || (where == 1 && err == FS_NOMEM));
        if (where < 2)
            CHECK_EQ(commits(), before + 1);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        ext4_mem_set_budget(0);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, "/f002", &st), FS_OK);
        CHECK_EQ(st.mtime.sec, 1600000000);                 // committed, not dropped
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// The journal's flush of an older transaction, when the log is full, walks its records, and for
// a block a newer transaction changed again it reads the log's copy, which allocates. An
// allocation the budget would refuse gives memory back first, and that must write nothing and
// drop nothing the walk holds: the first version wrote the block to its place, which ends the
// write the walk holds the record of and frees it (use after free in jbd_journal_flush_trans(),
// found by review, under ASan). Blocks wait unwritten in a write-back bracket (a file's open to
// write holds one), so a transaction a time of one changed block fills the 1,024-block log in
// 350 commits with every one of them still in it. From then each commit flushes the oldest, with
// the cache holding clean blocks to give and the budget no more.
// The log's free blocks, to its first unwritten transaction: 1,023 of the 1,024 at first.
static int log_room(void) {
    struct jbd_journal *j = ext4_mount_fs("/")->jbd_journal;
    int ring = 1023;
    return ring - (int)(((int)j->last - (int)j->start + ring) % ring);
}

TEST(the_journals_walk_is_left_alone_by_the_give_back) {
    unsigned tried = 0, spared = 0;
    for (unsigned trial = 0; trial < 60; trial++) {
        setup_default();
        char path[32];
        CHECK_EQ(ext4_cache_write_back("/", true), EOK);
        for (unsigned i = 0; i < 12; i++) {
            snprintf(path, sizeof path, "/p%u", i);
            CHECK_EQ(write_file(path, "x", 1), FS_OK);
        }
        CHECK_EQ(fs_sync_all(), FS_OK);                 // the oldest transaction: several blocks
        unsigned i = 0;
        // The log fills, every commit still in it, to two blocks free: the commit's second
        // block (after the descriptor's, which it holds) is the one that flushes the oldest
        // transaction, and its allocation the first the budget can refuse in the flush. A
        // commit of one changed block takes 3 blocks of the log, a new small file 2.
        while (log_room() > 2 && i < 800) {
            if (log_room() > 24) {                      // the same blocks again: the directory's...
                snprintf(path, sizeof path, "/m%u", i);
                CHECK_EQ(fs_mkdir(&FS_USER, path), FS_OK);
            } else if (log_room() % 3 == 2) {
                CHECK_EQ(fs_set_times(&FS_USER, "/p0", fs_time_s(1600000000 + i)), FS_OK);
            } else {
                snprintf(path, sizeof path, "/q%u", i);
                CHECK_EQ(write_file(path, "x", 1), FS_OK);
            }
            CHECK_EQ(fs_sync_all(), FS_OK);
            i++;
        }
        CHECK(log_room() >= 1 && log_room() <= 2);
        // This commit flushes the oldest transaction, with `cut` bytes less than it holds.
        CHECK_EQ(fs_set_times(&FS_USER, "/p0", fs_time_s(1600000000 + i)), FS_OK);
        fill_cache_clean_of(12);
        size_t h = held();
        ext4_mem_set_budget(h + 600u * trial);          // from none to 35 KB spare
        fs_err_t err = fs_sync_all();
        ext4_mem_set_budget(0);
        tried++;
        if (fs_ext4_read_only() == FS_EXT4_WRITABLE) {
            CHECK_EQ(err, FS_OK);
            spared++;
        } else {
            CHECK(err != FS_OK);                        // no room to flush: refused as a failure
        }
        ext4_cache_write_back("/", false);
        fs_unmount();
        mount_or_die();                                 // the journal replayed
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, "/p0", &st), FS_OK);
        CHECK(st.mtime.sec >= 1600000000 + i - 1);          // what was committed is there
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    printf("  %u budgets tried at the commit that flushes the log, %u of them committed\n",
           tried, spared);
    CHECK(spared > 10);
}

TEST(commits_that_checkpoint_under_a_tight_budget) {
    static soak_t k;
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home/a"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/home/a/soak"), FS_OK);
    memset(&k, 0, sizeof k);
    k.rnd = 7;
    k.nd = 1;
    strcpy(k.dirs[0], "/home/a/soak");
    unsigned remounts = 0, ok = 0;
    for (unsigned i = 0; i < 3000; i++) {
        ext4_mem_set_budget(held() + 6u * 1024u + soak_rand(&k) % (40u * 1024u));
        fs_err_t err = soak_call(&k, i);
        ok += err == FS_OK;
        if (i % 3 == 2)
            (void)fs_sync_all();                // a commit of its own, often at the journal's end
        if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
            ext4_mem_set_budget(0);
            fs_unmount();
            mount_or_die();                     // the journal replayed
            remounts++;
            k.nf = 0;                           // what the files are is the card's now
            k.nd = 1;
        }
    }
    ext4_mem_set_budget(0);
    printf("  %u calls ok of 3000, %u remounts after a read-only\n", ok, remounts);
    CHECK(ok > 900);                            // 997: a cut asks for 58 KB, so most are refused
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A call that reads fills the cache with blocks it can't keep: the budget leaves room for a few,
// and each read that finds none gets the clean blocks given back instead of ENOMEM.
TEST(a_read_in_a_call_finds_room_in_the_clean_cache) {
    setup();
    char path[32];
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "/f%03d", i);
        CHECK_EQ(write_file(path, big, 5000), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    ext4_mem_set_budget(held_trimmed() + 16 * 1024);
    fs_stat_t st;
    for (int round = 0; round < 3; round++)
        for (int i = 0; i < 100; i++) {
            snprintf(path, sizeof path, "/f%03d", i);
            CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
            CHECK_EQ(st.size, 5000);
        }
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f050", FS_O_READ), FS_OK);
    size_t got;
    CHECK_EQ(fs_read(&f, big + 10, 5000, &got), FS_OK);
    CHECK_EQ(got, 5000);
    CHECK_EQ(fs_close(&f), FS_OK);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- the heap short, not the budget (decision 33) -------------------------------------------

// From here the heap has `left` bytes free; 0: as many as asked for, as heap_has_all().
static void heap_leaves(size_t left) {
    ramdisk_heap = left ? ramdisk_heap_used + left : 0;
}

static fs_err_t replace_with(const char *path, const char *text) {
    fs_file_t f;
    size_t put;
    fs_err_t err = fs_open(&f, &FS_USER, "/d/state.part", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    err = fs_write(&f, text, strlen(text), &put);
    if (err == FS_OK)
        err = fs_sync(&f);
    fs_err_t closed = fs_close(&f);
    if (err == FS_OK)
        err = closed;
    return err == FS_OK ? fs_rename(&FS_USER, "/d/state.part", path, FS_RENAME_REPLACE) : err;
}

static fs_err_t short_append(void) {
    fs_file_t f;
    size_t put;
    fs_err_t err = fs_open(&f, &FS_USER, "/d/log", FS_O_WRITE | FS_O_APPEND);
    if (err != FS_OK)
        return err;
    err = fs_write(&f, big, 6000, &put);
    fs_err_t closed = fs_close(&f);
    return err == FS_OK ? closed : err;
}

static fs_err_t short_create(void) { return write_file("/d/new", big, 9000); }
static fs_err_t short_mkdir(void) { return fs_mkdir(&FS_USER, "/d/newdir"); }
static fs_err_t short_save(void) { return replace_with("/d/state", "after"); }
static fs_err_t short_remove(void) { return fs_remove(&FS_USER, "/d/log"); }
static fs_err_t short_over(void) {
    return fs_rename(&FS_USER, "/d/log", "/d/state", FS_RENAME_REPLACE);
}
static fs_err_t short_cut(void) {               // doesn't join: commits the group at its start
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_USER, "/d/log", FS_O_READ | FS_O_WRITE);
    if (err != FS_OK)
        return err;
    err = fs_seek(&f, 100);
    if (err == FS_OK)
        err = fs_truncate(&f);
    fs_err_t closed = fs_close(&f);
    return err == FS_OK ? closed : err;
}
static fs_err_t short_age(void) {               // a group's age: fs_background() commits it
    bool more;
    ticks_now += 5000;
    return fs_background(&more);
}

static const struct {
    const char *name;
    fs_err_t (*run)(void);
} short_ops[] = {
    { "append", short_append }, { "create", short_create }, { "mkdir", short_mkdir },
    { "state save", short_save }, { "remove", short_remove }, { "rename over", short_over },
    { "cut", short_cut }, { "sync", fs_sync_all }, { "age", short_age },
};

// One call and a sync, with a group open and the cache full, on a heap short in bytes (`left`) or
// in runs of a block's length (`runs`): done, or refused with the card still writable, the group
// kept and the volume clean. True if the call went through.
static bool heap_short_case(size_t op, size_t left, unsigned runs) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    ext4_mem_set_budget(64u * 1024u);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/log", big, 5000), FS_OK);
    CHECK_EQ(write_file("/d/state", "before", 6), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(write_file("/g", big, 3000), FS_OK);       // the open group
    CHECK(ext4_trans_group_blocks("/") > 0);
    heap_leaves(left);
    ramdisk_heap_runs = runs ? ramdisk_heap_bigs + runs - 1 : 0;
    fs_err_t err = short_ops[op].run();
    fs_err_t sync = fs_sync_all();
    bool good = fs_ext4_read_only() == FS_EXT4_WRITABLE && (err == FS_OK || err == FS_NOMEM) &&
                (sync == FS_OK || sync == FS_NOMEM);
    if (!good)
        fprintf(stderr, "%s, %zu bytes, %u runs: %s, then %s, read-only %d\n", short_ops[op].name,
                left, runs, fs_strerror(err), fs_strerror(sync), (int)fs_ext4_read_only());
    CHECK(good);
    heap_has_all();
    CHECK_EQ(fs_mkdir(&FS_USER, "/after"), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    mount_or_die();
    fs_stat_t st;
    CHECK(fs_stat(&FS_USER, "/g", &st) == FS_OK && st.size == 3000);    // nothing of it lost
    return err == FS_OK;
}

TEST(a_short_heap_refuses_a_call_at_its_start) {
    fill_big();
    for (size_t op = 0; op < sizeof short_ops / sizeof short_ops[0]; op++) {
        size_t from = 0;
        for (size_t kb = 1; kb <= 81; kb += 8) {
            bool ok = heap_short_case(op, kb * 1024, 0);
            if (!ok)
                from = kb + 8;
        }
        // At the reserve and above every call goes through, as with a heap that has no end.
        printf("  %s: goes through from %zu KB free\n", short_ops[op].name, from);
        CHECK(from <= 65);
        for (unsigned runs = 1; runs <= 16; runs += 3)
            heap_short_case(op, 0, runs);
        CHECK(heap_short_case(op, 0, 17));
    }
}

// The card fails its writes on a short heap, with committed blocks waiting to be written to their
// place: the call that finds no room because they can't be is refused for the card's error, not
// for memory (#1580).
TEST(a_failed_write_is_not_said_to_be_memory) {
    fill_big();
    unsigned failed = 0;
    for (size_t op = 0; op < sizeof short_ops / sizeof short_ops[0]; op++) {
        for (size_t kb = 1; kb <= 81; kb += 8) {
            setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
            ext4_mem_set_budget(64u * 1024u);
            CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
            CHECK_EQ(write_file("/d/log", big, 5000), FS_OK);
            CHECK_EQ(write_file("/d/state", "before", 6), FS_OK);
            CHECK_EQ(write_file("/r", big + 1, 64u << 10), FS_OK);
            ext4_cache_write_back("/", true);
            CHECK_EQ(fs_sync_all(), FS_OK);
            CHECK_EQ(write_file("/g", big, 3000), FS_OK);
            heap_leaves(kb * 1024);
            card_fails_writes();
            const fs_err_t err = short_ops[op].run();
            const bool ro = fs_ext4_read_only() == FS_EXT4_RO_WRITE_ERROR;
            if (ro && err == FS_NOMEM)
                fprintf(stderr, "%s, %zu KB: %s\n", short_ops[op].name, kb, fs_strerror(err));
            CHECK(!ro || (err != FS_OK && err != FS_NOMEM));
            failed += ro;
            card_works();
            heap_has_all();
            ext4_mem_set_budget(0);
            if (ro) {
                press_cache();
                CHECK(rd.bd.drained);
                CHECK_EQ(cache_differs(), 0);
                writes_refused();
                reads_go_on();
            }
            ext4_cache_write_back("/", false);
            recover_and_check();
        }
    }
    CHECK(failed > 0);
}

// The group's commit fails at a call's start, and the call reads on, down a path that fills the
// cache: it empties the cache partway. The next read that needs room empties it again: what the call
// left there may not be on the card (decision 32).
TEST(a_cache_emptied_partway_is_emptied_again) {
    fill_big();
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    ext4_mem_set_budget(64u * 1024u);
    char path[64] = "/d";
    CHECK_EQ(fs_mkdir(&FS_USER, path), FS_OK);
    CHECK_EQ(write_file("/d/log", big, 5000), FS_OK);
    CHECK_EQ(write_file("/d/state", "before", 6), FS_OK);
    CHECK_EQ(write_file("/r", big + 1, 64u << 10), FS_OK);
    for (unsigned i = 0; i < 12; i++) {
        strcat(path, "/e");
        CHECK_EQ(fs_mkdir(&FS_USER, path), FS_OK);
    }
    strcat(path, "/new");
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/d/log"), FS_OK);     // so a call that may allocate commits first
    card_fails_writes();
    const fs_err_t err = fs_mkdir(&FS_USER, path);
    CHECK(err != FS_OK && err != FS_NOMEM);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    CHECK(fs_ext4_drained() && !rd.bd.drained);
    card_works();
    press_cache();
    CHECK(rd.bd.drained);
    CHECK_EQ(cache_differs(), 0);
    writes_refused();
    reads_go_on();
    ext4_mem_set_budget(0);
    recover_and_check();
}

// A tree for the cases below, committed, and the heap at its reserve with the cache given back; what
// lwext4 then holds.
static size_t at_the_reserve(void) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    ext4_mem_set_budget(64u * 1024u);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/empty"), FS_OK);
    CHECK_EQ(write_file("/d/log", big, 5000), FS_OK);
    CHECK_EQ(write_file("/d/state", "before", 6), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    size_t idle = held_trimmed();
    heap_leaves(ramdisk_heap_reserve);
    return idle;
}

static void reserve_done(void) {
    heap_has_all();
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// What a call took of the heap's reserve is back when it returns, whatever it left in the cache
// and whatever it says: calls that write, names that are missing or there already, a handle's
// size, a directory's own.
TEST(the_heaps_reserve_is_given_back_after_a_call) {
    size_t idle = at_the_reserve();
    for (size_t op = 0; op < sizeof short_ops / sizeof short_ops[0]; op++) {
        if (!exists("/d/log"))
            CHECK_EQ(write_file("/d/log", big, 5000), FS_OK);
        CHECK_EQ(short_ops[op].run(), FS_OK);
        CHECK(held() <= idle + 1024);
    }
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    reserve_done();

    idle = at_the_reserve();
    fs_file_t f;
    fs_dir_t d;
    fs_stat_t st;
#define BACK(call, want) do { CHECK_EQ((call), (want)); CHECK(held() <= idle + 1024); } while (0)
    BACK(fs_stat(&FS_USER, "/d/none", &st), FS_NOENT);
    BACK(fs_stat(&FS_USER, "/d/none/x", &st), FS_NOPATH);
    BACK(fs_stat(&FS_USER, "/d/log/x", &st), FS_NOTDIR);
    BACK(fs_open(&f, &FS_USER, "/d/none", FS_O_READ), FS_NOENT);
    BACK(fs_remove(&FS_USER, "/d/none"), FS_NOENT);
    BACK(fs_mkdir(&FS_USER, "/d/empty"), FS_EXIST);
    BACK(fs_opendir(&d, &FS_USER, "/d/none"), FS_NOPATH);
    BACK(fs_remove(&FS_USER, "/d/empty"), FS_OK);
    BACK(fs_open(&f, &FS_USER, "/d/log", FS_O_READ), FS_OK);
    BACK(fs_size(&f), 5000);
    BACK(fs_seek(&f, 100), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    BACK(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    BACK(fs_dir_size(&d), 8192);
    CHECK_EQ(fs_closedir(&d), FS_OK);
#undef BACK
    reserve_done();
}

// Once an error has left the card read-only, what the call holds of the reserve goes too, unwritten.
TEST(the_heaps_reserve_is_given_back_by_a_read_only_card) {
    size_t idle = at_the_reserve();
    card_fails_writes();
    CHECK(short_save() != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    printf("  %zu bytes held read-only, %zu before\n", held(), idle);
    CHECK(held() <= idle + 2048);                       // and the lost transaction's records
    CHECK_EQ(cache_differs(), 0);
    CHECK(exists("/d/state"));                          // reads go on
    CHECK(held() <= idle + 2048);
    card_works();
    heap_has_all();
    ext4_mem_set_budget(0);
    recover_and_check();
}

// A listing on a heap at its reserve keeps what one call read for the rest of that call.
TEST(a_listing_at_the_heaps_reserve_reads_little_twice) {
    at_the_reserve();
    heap_has_all();
    char path[32];
    for (int i = 0; i < 60; i++) {
        snprintf(path, sizeof path, "/d/n%02d", i);
        CHECK_EQ(write_file(path, "x", 1), FS_OK);
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    held_trimmed();
    heap_leaves(ramdisk_heap_reserve);
    uint64_t reads = rd.reads;
    fs_dir_t d;
    fs_stat_t st;
    unsigned names = 0;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        names++;
    CHECK_EQ(fs_closedir(&d), FS_OK);
    printf("  %u names, %u card reads\n", names, (unsigned)(rd.reads - reads));
    CHECK_EQ(names, 63);
    CHECK(rd.reads - reads <= 6 * names);
    reserve_done();
}

// A heap with no room for the open group's commit: a sync says so and the group stays, its age
// starts again and fs_ext4_group_late() says it waits, once per wait; before a reset the commit
// is tried all the same, and here what it takes is there.
TEST(a_group_waits_for_room_but_not_before_a_reset) {
    at_the_reserve();
    heap_has_all();
    CHECK_EQ(fs_set_times(&FS_USER, "/d/log", fs_time_s(1600000000)), FS_OK);
    held_trimmed();
    uint32_t before = commits();
    heap_leaves(10 * 1024);
    CHECK_EQ(fs_sync_all(), FS_NOMEM);
    CHECK(!fs_ext4_group_late());                       // not past its age
    CHECK_EQ(short_age(), FS_NOMEM);
    CHECK(fs_ext4_group_late());
    CHECK(fs_ext4_group_wait_ms() > 0);                 // asked again an age later
    CHECK_EQ(commits(), before);
    heap_has_all();
    CHECK_EQ(short_age(), FS_OK);
    CHECK(!fs_ext4_group_late());
    CHECK_EQ(fs_set_times(&FS_USER, "/d/log", fs_time_s(1600000001)), FS_OK);
    CHECK(!fs_ext4_group_late());
    held_trimmed();
    heap_leaves(10 * 1024);
    CHECK_EQ(fs_sync_all(), FS_NOMEM);
    CHECK_EQ(fs_sync_for_reset(), FS_OK);
    CHECK_EQ(commits(), before + 2);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    heap_has_all();
    ext4_mem_set_budget(0);
    power_cut();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d/log", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1600000001);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A file's writes still share commits while the heap keeps its reserve: with 40 KB above it.
TEST(writes_share_commits_above_the_heaps_reserve) {
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
    fill_big();
    ext4_mem_set_budget(64u * 1024u);
    held_trimmed();
    for (size_t above = 0; above <= 40; above += 10) {
        heap_leaves(ramdisk_heap_reserve + above * 1024);
        uint32_t before = commits();
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_USER, "/copy", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
        for (int i = 0; i < 128; i++) {
            size_t n = 0;
            CHECK_EQ(fs_write(&f, big, 4096, &n), FS_OK);
        }
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        printf("  %zu KB above the reserve: %u commits for 128 writes\n", above,
               (unsigned)(commits() - before));
        if (above == 40)
            CHECK(commits() - before <= 8);
    }
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    heap_has_all();
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// The soak's mix with another amount of heap free before every call, as other users of it come
// and go, down to none.
TEST(soak_mix_on_a_heap_that_comes_and_goes) {
    static soak_t k;
    unsigned ok = 0, refused = 0;
    for (uint32_t seed = 1; seed <= 3; seed++) {
        setup_grouped(FS_EXT4_GROUP_SYNC, 256, 8);
        fill_big();
        ext4_mem_set_budget(64u * 1024u);
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/soak"), FS_OK);
        memset(&k, 0, sizeof k);
        k.rnd = seed;
        k.nd = 1;
        strcpy(k.dirs[0], "/soak");
        for (unsigned i = 0; i < 1500; i++) {
            heap_leaves(1 + soak_rand(&k) % (100u * 1024u));
            fs_err_t err = soak_call(&k, i);
            heap_leaves(1 + soak_rand(&k) % (100u * 1024u));
            if (i % 7 == 6)
                ticks_now += 1100;
            bool more;
            fs_err_t then = i % 5 == 4 ? fs_sync_all() : fs_background(&more);
            CHECK(then == FS_OK || then == FS_NOMEM);
            ok += err == FS_OK;
            refused += err == FS_NOMEM;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
                fprintf(stderr, "seed %u, call %u: the card went read-only\n", seed, i);
                CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
                break;
            }
        }
        heap_has_all();
        ext4_mem_set_budget(0);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    printf("  %u calls went through, %u refused\n", ok, refused);
    CHECK(ok > 1000 && refused > 100);
}

// Random work on files whose every word names the file and its version, with another heap (bytes, or
// runs of a block's length) before each call and between a file's open, write and close, in groups of
// several sizes and two budgets, cut after a random write: the card never goes read-only, what a sync
// had put on it is there, no file holds another's data, and the volume is clean.
enum { MIX_FILES = 12, MIX_CALLS = 400, MIX_WORDS = 5000 };

typedef struct {
    bool there, touched;                // touched: changed since the last sync
    uint32_t version;
    uint64_t size;
} mix_file_t;

static mix_file_t mix_now[MIX_FILES], mix_synced[MIX_FILES];
static mix_file_t mix_cut_now[MIX_FILES], mix_cut_synced[MIX_FILES];
static uint8_t *mix_image;              // the card at the cut
static uint64_t mix_writes_left;        // to the cut; 0: made
static soak_t mix_rnd;

static void mix_cut(void) {
    memcpy(mix_image, rd.image, IMAGE_BYTES);
    memcpy(mix_cut_now, mix_now, sizeof mix_now);
    memcpy(mix_cut_synced, mix_synced, sizeof mix_synced);
    mix_writes_left = 0;
}

static void mix_on_write(void *ctx, uint64_t sector, uint32_t count, const void *buf) {
    (void)ctx;
    (void)sector;
    (void)count;
    (void)buf;
    if (mix_writes_left == 1)
        mix_cut();
    else if (mix_writes_left)
        mix_writes_left--;
}

static void mix_heap(void) {
    heap_has_all();
    if (soak_rand(&mix_rnd) % 4 == 0)
        ramdisk_heap_runs = ramdisk_heap_bigs + 1 + soak_rand(&mix_rnd) % 19;
    else
        heap_leaves(1 + soak_rand(&mix_rnd) % (110u * 1024u));
}

static unsigned mix_ok, mix_refused;

static fs_err_t mixed(fs_err_t err) {
    mix_ok += err == FS_OK;
    mix_refused += err == FS_NOMEM;
    CHECK(err == FS_OK || err == FS_NOMEM || err == FS_NOENT || err == FS_NOSPC);
    return err;
}

// `n` of words of the file's version written at `path`, each step on another heap.
static fs_err_t mix_write(const char *path, unsigned flags, unsigned n, uint32_t version, bool sync) {
    static uint32_t words[MIX_WORDS];
    size_t count = 1 + soak_rand(&mix_rnd) % MIX_WORDS, put = 0;
    for (size_t i = 0; i < count; i++)
        words[i] = (0xA00u | n) << 20 | version;
    fs_file_t f;
    fs_err_t err = mixed(fs_open(&f, &FS_ROOT, path, FS_O_WRITE | FS_O_CREATE | flags));
    if (err != FS_OK)
        return err;
    mix_heap();
    err = mixed(fs_write(&f, words, count * sizeof words[0], &put));
    mix_heap();
    if (err == FS_OK && sync)
        err = mixed(fs_sync(&f));
    mix_heap();
    fs_err_t closed = mixed(fs_close(&f));
    return err != FS_OK ? err : closed;
}

static void mix_look(unsigned n, const char *path, uint32_t version) {
    fs_stat_t st;
    heap_has_all();
    mix_now[n].there = fs_stat(&FS_ROOT, path, &st) == FS_OK;
    if (mix_now[n].there) {
        mix_now[n].size = st.size;
        mix_now[n].version = version;
    }
}

static void mix_call(unsigned i, uint32_t *versions) {
    unsigned n = soak_rand(&mix_rnd) % MIX_FILES, kind = soak_rand(&mix_rnd) % 8;
    char path[32];
    snprintf(path, sizeof path, "/n%02u", n);
    uint32_t version = mix_now[n].version;
    mix_heap();
    if (kind <= 2) {                            // an append, or a file made
        mix_now[n].touched = true;
        if (!mix_now[n].there)
            version = ++versions[n];
        mix_write(path, FS_O_APPEND, n, version, false);
        mix_look(n, path, version);
    } else if (kind <= 4) {
        mix_now[n].touched = true;
        mixed(fs_remove(&FS_ROOT, path));
        mix_look(n, path, version);
    } else if (kind == 5) {                     // staged, and renamed over
        version = ++versions[n];
        mixed(fs_remove(&FS_ROOT, "/part"));
        mix_heap();
        bool sync = soak_rand(&mix_rnd) & 1;
        if (mix_write("/part", FS_O_TRUNC, n, version, sync) != FS_OK)
            return;
        mix_now[n].touched = true;
        bool moved = mixed(fs_rename(&FS_ROOT, "/part", path, FS_RENAME_REPLACE)) == FS_OK;
        mix_look(n, path, moved ? version : mix_now[n].version);
    } else if (kind == 6) {
        if (mixed(fs_sync_all()) == FS_OK)
            for (unsigned k = 0; k < MIX_FILES; k++) {
                mix_now[k].touched = false;
                mix_synced[k] = mix_now[k];
            }
    } else {
        bool more;
        ticks_now += soak_rand(&mix_rnd) % 1500;
        mixed(fs_background(&more));
        mix_heap();
        snprintf(path, sizeof path, "/dir%u", i);
        mixed(fs_mkdir(&FS_ROOT, path));
    }
}

static const char *mix_wrong(unsigned n) {
    static uint32_t words[512u << 10];
    const mix_file_t *synced = &mix_cut_synced[n];
    bool same = !mix_cut_now[n].touched;        // as at the last sync
    char path[32];
    fs_stat_t st;
    snprintf(path, sizeof path, "/n%02u", n);
    bool there = fs_stat(&FS_ROOT, path, &st) == FS_OK;
    if (same && (there != synced->there || (there && st.size != synced->size)))
        return "not as synced";
    if (!there || !st.size)
        return NULL;
    fs_file_t f;
    size_t got = 0;
    if (fs_open(&f, &FS_ROOT, path, FS_O_READ) != FS_OK)
        return "doesn't open";
    fs_err_t err = fs_read(&f, words, st.size < sizeof words ? st.size : sizeof words, &got);
    fs_close(&f);
    if (err != FS_OK)
        return "doesn't read";
    for (size_t i = 0; i < got / sizeof words[0]; i++)
        if (words[i] != words[0] || words[i] >> 20 != (0xA00u | n))
            return "another's data";
    return same && (words[0] & 0xFFFFFu) != synced->version ? "an older version" : NULL;
}

static bool mix_run(uint32_t seed) {
    static const uint32_t blocks[] = { 4, 8, 16, 64 };
    uint32_t versions[MIX_FILES] = { 0 };
    mix_rnd.rnd = seed;
    setup_grouped(FS_EXT4_GROUP_SYNC, 256, blocks[soak_rand(&mix_rnd) % 4]);
    ext4_mem_set_budget(soak_rand(&mix_rnd) & 1 ? 64u * 1024u : 512u * 1024u);
    memset(mix_now, 0, sizeof mix_now);
    memset(mix_synced, 0, sizeof mix_synced);
    mix_writes_left = 1 + soak_rand(&mix_rnd) % 1500;
    rd.on_write = mix_on_write;
    bool writable = true;
    for (unsigned i = 0; i < MIX_CALLS && mix_writes_left && writable; i++) {
        mix_call(i, versions);
        writable = fs_ext4_read_only() == FS_EXT4_WRITABLE;
        if (!writable)
            fprintf(stderr, "seed %u, call %u: the card went read-only\n", seed, i);
    }
    CHECK(writable);
    if (mix_writes_left)
        mix_cut();                              // the workload's end
    rd.on_write = NULL;
    heap_has_all();
    ext4_mem_set_budget(0);
    fs_unmount();
    memcpy(rd.image, mix_image, IMAGE_BYTES);
    fs_ext4_device_t d = device(test_params);
    fs_ext4_attach(&d);
    mount_or_die();
    for (unsigned n = 0; n < MIX_FILES; n++) {
        const char *wrong = mix_wrong(n);
        if (wrong)
            fprintf(stderr, "seed %u: /n%02u: %s\n", seed, n, wrong);
        CHECK(!wrong);
    }
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    return writable;
}

TEST(random_calls_and_a_cut_on_a_changing_heap) {
    enum { SEEDS = 80 };
    unsigned read_only = 0;
    mix_image = malloc(IMAGE_BYTES);
    CHECK(mix_image != NULL);
    mix_ok = mix_refused = 0;
    for (uint32_t seed = 1; seed <= SEEDS; seed++)
        read_only += !mix_run(seed);
    free(mix_image);
    printf("  %d runs: %u calls went through, %u refused, %u runs left the card read-only\n", SEEDS,
           mix_ok, mix_refused, read_only);
    CHECK(mix_refused > 100);
}

// What is held for a call is enough for it (#1662): from its first change to its end another user
// of the heap has all the rest, on a card over 16 GB with each new block in another block group.
// The directories' blocks fill and split on the way (at 113, 225, 408 to 444 names of 27 bytes),
// and lwext4 passes the budget of 64 KB. Without the hold the card was read-only at 113.
TEST(a_call_needs_no_more_than_it_holds) {
    ramdisk_t small = card_of(60ull << 30);
    char a[64], b[64];
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/q"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/r"), FS_OK);
    ext4_mem_set_budget(64u * 1024u);
    scatter_rand = 78;
    ext4_mem_reset_peak();
    unsigned failed = 0;
    for (unsigned i = 0; i < 460 && !failed; i++) {
        CHECK_EQ(write_file("/s", "", 0), FS_OK);
        scatter_apart = 1;
        scatter = true;
        ramdisk_heap_closes = true;
        snprintf(a, sizeof a, "/p/dir-with-a-longer-name-%04u", i);
        failed += fs_mkdir(&FS_USER, a) != FS_OK;
        failed += held() > 64u * 1024u;         // back within the budget at its end
        snprintf(a, sizeof a, "/q/fil-with-a-longer-name-%04u", i);
        failed += write_file(a, "", 0) != FS_OK;
        snprintf(b, sizeof b, "/r/ren-with-a-longer-name-%04u", i);
        failed += fs_rename(&FS_USER, "/s", b, 0) != FS_OK;
        failed += fs_sync_all() != FS_OK;
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        scatter = false;
        scatter_apart = 0;
        if (failed)
            printf("  %u names in: read-only %d\n", i, (int)fs_ext4_read_only());
    }
    // With the heap open: what a call took past the budget goes back at its end.
    // Also with an open group that may keep more blocks than the budget has.
    CHECK_EQ(fs_mkdir(&FS_USER, "/o"), FS_OK);
    fs_ext4_group_set(&(fs_ext4_group_t){FS_EXT4_GROUP_SYNC, 4096, FS_EXT4_GROUP_MS, 64});
    scatter_apart = 1;
    scatter = true;
    for (unsigned i = 0; i < 460 && !failed; i++) {
        snprintf(a, sizeof a, "/o/dir-with-a-longer-name-%04u", i);
        failed += fs_mkdir(&FS_USER, a) != FS_OK || held() > 64u * 1024u;
    }
    scatter = false;
    scatter_apart = 0;
    ext4_mem_stats_t ms;
    ext4_mem_stats(&ms);
    printf("  at most %zu bytes at once\n", ms.peak);
    CHECK_EQ(failed, 0u);
    CHECK(ms.peak > 64u * 1024u);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// The same for a directory that comes without an index, one block, and gets one.
TEST(an_index_is_made_in_what_is_held) {
    ramdisk_t small = card_of(60ull << 30);
    enum { DIRS = 24, FULL = 37 };              // names of 100 bytes in a block with "." and ".."
    char a[160], b[160];
    struct ext4_sblock *sb = &ext4_mount_fs("/")->sb;
    const uint32_t features = sb->features_compatible;
    sb->features_compatible = features & ~(uint32_t)EXT4_FCOM_DIR_INDEX;
    for (unsigned d = 0; d < DIRS; d++) {
        snprintf(a, sizeof a, "/p%02u", d);
        CHECK_EQ(fs_mkdir(&FS_USER, a), FS_OK);
        for (unsigned i = 0; i < FULL; i++) {
            snprintf(a, sizeof a, "/p%02u/%0100u", d, i);
            CHECK_EQ(write_file(a, "", 0), FS_OK);
        }
    }
    sb->features_compatible = features;
    ext4_mem_set_budget(64u * 1024u);
    scatter_rand = 78;
    unsigned failed = 0;
    size_t peak[3] = {0};
    for (unsigned d = 0; d < DIRS; d++) {
        CHECK_EQ(write_file("/s", "", 0), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ext4_cache_trim("/", true);
        ext4_mem_reset_peak();
        scatter_apart = 1;
        scatter = true;
        ramdisk_heap_closes = true;
        snprintf(b, sizeof b, "/p%02u/%0*u", d, d % 2 ? 130 : 100, 1000u);
        failed += (d % 3 == 0 ? fs_mkdir(&FS_USER, b)
                   : d % 3 == 1 ? write_file(b, "", 0)
                                : fs_rename(&FS_USER, "/s", b, 0)) != FS_OK;
        failed += fs_sync_all() != FS_OK;
        ext4_mem_stats_t ms;
        ext4_mem_stats(&ms);
        if (ms.peak > peak[d % 3])
            peak[d % 3] = ms.peak;
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        scatter = false;
        scatter_apart = 0;
        snprintf(a, sizeof a, "/p%02u", d);
        struct ext4_inode_ref ref;
        CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), inode_of(a), &ref), EOK);
        CHECK(ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX));
        CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
    }
    printf("  a mkdir took %zu bytes, a create %zu, a move %zu\n", peak[0], peak[1], peak[2]);
    CHECK_EQ(failed, 0u);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// And the calls that put a name into the removal directory: a file replaced, moved there or emptied
// by a swap, while that directory's blocks of names fill and split.
TEST(a_move_to_the_removal_directory_needs_no_more_than_is_held) {
    ramdisk_t small = card_of(60ull << 30);
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    ext4_mem_set_budget(64u * 1024u);
    scatter_rand = 78;
    scatter_apart = 1;
    scatter = true;
    unsigned failed = 0, i = 0;
    for (; i < 1300 && !failed; i++) {
        // Its blocks lie in too many groups for one step: the background's, which isn't run, so
        // that the names stay.
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        CHECK_EQ(write_file("/p/new", "x", 1), FS_OK);
        CHECK_EQ(write_file("/p/old", big, 4 * 4096), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ramdisk_heap_closes = true;
        fs_err_t e;
        fs_file_t f;
        switch (i % 3) {
        case 0:
            e = fs_rename(&FS_USER, "/p/new", "/p/old", FS_RENAME_REPLACE);
            break;
        case 1:
            e = fs_remove(&FS_USER, "/p/old");
            break;
        default:
            e = fs_open(&f, &FS_USER, "/p/old", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
            if (e == FS_OK)
                e = fs_close(&f);
        }
        failed += e != FS_OK;
        if (failed)
            printf("  call %u: %s, read-only %d\n", i, fs_strerror(e), (int)fs_ext4_read_only());
    }
    ramdisk_heap_closes = scatter = false;
    ramdisk_heap = 0;
    scatter_apart = 0;
    ext4_mem_set_budget(0);
    CHECK_EQ(failed, 0u);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// A replace that joins an open group, the same: with the commit at its end.
TEST(a_replace_in_a_group_needs_no_more_than_is_held) {
    ramdisk_t small = card_of(60ull << 30);
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_SYNC, 4096, FS_EXT4_GROUP_MS, 64 });
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    CHECK_EQ(write_file("/p/a", "a", 1), FS_OK);
    CHECK_EQ(write_file("/p/b", "b", 1), FS_OK);
    CHECK_EQ(over("/p/a", "/p/b"), FS_OK);          // makes the removal directory
    scatter_rand = 79;
    scatter_apart = 1;
    scatter = true;
    unsigned failed = 0, joined = 0;
    for (unsigned i = 0; i < 800 && !failed; i++) {
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        CHECK_EQ(write_file("/p/old", big, 4 * 4096), FS_OK);       // stays in the removal directory
        CHECK_EQ(fs_sync_all(), FS_OK);
        CHECK_EQ(write_file("/p/new", big, 2 * 4096), FS_OK);
        CHECK(ext4_trans_group_blocks("/") > 0);
        uint32_t c = commits();
        ramdisk_heap_closes = true;
        fs_err_t e = over("/p/new", "/p/old");
        joined += commits() == c + 1;
        failed += e != FS_OK;
        if (failed)
            printf("  call %u: %s, read-only %d\n", i, fs_strerror(e), (int)fs_ext4_read_only());
    }
    ramdisk_heap_closes = scatter = false;
    ramdisk_heap = 0;
    scatter_apart = 0;
    CHECK_EQ(failed, 0u);
    printf("  %u of 800 joined\n", joined);
    CHECK(joined > 700);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// A small directory without an index, as Linux makes them: a mkdir with room for its name
// there asks for no more than in one with an index.
TEST(a_directory_without_an_index_asks_for_no_more) {
    for (int plain = 0; plain < 2; plain++) {
        setup();
        CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_USER, "/p/a"), FS_OK);
        if (plain) {
            struct ext4_inode_ref ref;
            CHECK_EQ(ext4_fs_get_inode_ref(ext4_mount_fs("/"), inode_of("/p"), &ref), EOK);
            ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_INDEX);
            ref.dirty = true;
            CHECK_EQ(ext4_fs_put_inode_ref(&ref), EOK);
        }
        ext4_mem_set_budget(64u * 1024u);
        ext4_cache_trim("/", true);
        heap_leaves(70u * 1024u);
        CHECK_EQ(fs_mkdir(&FS_USER, "/p/b"), FS_OK);
        heap_has_all();
        ext4_mem_set_budget(0);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
}

// Takes the free inodes out of every block group's count, and puts them back.
static void inodes_gone(bool gone) {
    static uint32_t taken[1024];
    struct ext4_fs *fs = ext4_mount_fs("/");
    uint32_t groups = ext4_block_group_cnt(&fs->sb);
    CHECK(groups <= 1024);
    for (uint32_t g = 0; g < groups && g < 1024; g++) {
        struct ext4_block_group_ref bg;
        CHECK_EQ(ext4_fs_get_block_group_ref(fs, g, &bg), EOK);
        uint32_t n = ext4_bg_get_free_inodes_count(bg.block_group, &fs->sb);
        if (gone)
            taken[g] = n;
        ext4_bg_set_free_inodes_count(bg.block_group, &fs->sb, gone ? 0 : n + taken[g]);
        bg.dirty = true;
        CHECK_EQ(ext4_fs_put_block_group_ref(&bg), EOK);
    }
}

// The same file with no inode left for the removal directory: it is removed in the call.
TEST(a_removal_in_the_call_needs_no_more_than_is_held) {
    ramdisk_t small = card_of(60ull << 30);
    scatter_rand = 78;
    scatter_apart = 1;
    write_scattered("/long", 1500);
    inodes_gone(true);
    CHECK_EQ(fs_mkdir(&FS_USER, "/none"), FS_NOSPC);
    ext4_mem_set_budget(64u * 1024u);
    ext4_cache_trim("/", true);
    ramdisk_heap_closes = true;
    CHECK_EQ(fs_remove(&FS_USER, "/long"), FS_OK);
    ramdisk_heap_closes = false;
    ramdisk_heap = 0;
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    CHECK(!exists("/long"));
    CHECK(!exists("/.removing"));
    scatter_apart = 0;
    ext4_mem_set_budget(0);
    inodes_gone(false);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// The same of a file that is replaced, in as many block groups as go in the call: it is removed
// there, in the group after the replace's.
TEST(a_replaced_files_removal_needs_no_more_than_is_held) {
    unsigned removed = 0;
    for (unsigned blocks = 1; blocks <= 8; blocks++) {
        ramdisk_t small = card_of(60ull << 30);
        CHECK_EQ(write_file("/a", "a", 1), FS_OK);
        CHECK_EQ(write_file("/b", "b", 1), FS_OK);
        CHECK_EQ(over("/a", "/b"), FS_OK);              // makes the removal directory
        scatter_rand = 78 + blocks;
        scatter_apart = 1;
        write_scattered("/old", blocks);
        CHECK_EQ(write_file("/new", "new", 3), FS_OK);
        CHECK_EQ(fs_sync_all(), FS_OK);
        ext4_mem_set_budget(64u * 1024u);
        ext4_cache_trim("/", true);
        ramdisk_heap_closes = true;
        fs_err_t e = over("/new", "/old");
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        char left[300];
        first_queued(left, sizeof left);
        printf("  %u blocks apart: %s, read-only %d, %s\n", blocks, fs_strerror(e),
               (int)fs_ext4_read_only(), left[0] ? "left to the background" : "removed");
        removed += !left[0];
        CHECK_EQ(e, FS_OK);
        CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
        fs_stat_t st;
        CHECK(fs_stat(&FS_USER, "/old", &st) == FS_OK && st.size == 3);
        scatter_apart = 0;
        ext4_mem_set_budget(0);
        fs_unmount();
        CHECK_EQ(fsck(), 0);
        large_card_done(small);
    }
    CHECK(removed >= 2);
}

// The background's steps of a long scattered file, and its last, which frees the extent tree.
TEST(a_background_removal_needs_no_more_than_is_held) {
    ramdisk_t small = card_of(60ull << 30);
    scatter_rand = 78;
    scatter_apart = 1;
    write_scattered("/long", 1500);
    ext4_mem_set_budget(64u * 1024u);
    CHECK_EQ(fs_remove(&FS_USER, "/long"), FS_OK);
    fs_err_t e = FS_OK;
    unsigned steps = 0;
    for (bool more = true; more && e == FS_OK; steps++) {
        ext4_cache_trim("/", true);
        ramdisk_heap_closes = true;
        e = fs_background(&more);
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
    }
    printf("  %u steps: %s\n", steps, fs_strerror(e));
    CHECK_EQ(e, FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    scatter_apart = 0;
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

// The same in a directory so large that a split makes its index or its extent tree grow: with names
// of 250 bytes at about 5,300, 7,200 and 10,800, and from 14,250 on every lookup reads a block
// more. Each call has only what is held for it, some removals at the end too.
enum { GROW_CREATE, GROW_RENAME, GROW_MKDIR };

static void large_directory(int kind, unsigned names) {
    ramdisk_t small = card_of(60ull << 30);
    char path[300];
    size_t peak = 0;
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    ext4_mem_set_budget(64u * 1024u);
    scatter_rand = 78;
    unsigned i = 0;
    for (fs_err_t e = FS_OK; i < names && e == FS_OK; i++) {
        snprintf(path, sizeof path, "/p/%0250u", i * 2654435761u);
        if (kind == GROW_RENAME)                // of a directory: its ".." changes too
            CHECK_EQ(fs_mkdir(&FS_USER, "/s"), FS_OK);
        ext4_cache_trim("/", true);
        ext4_mem_reset_peak();
        scatter_apart = 1;
        scatter = ramdisk_heap_closes = true;
        e = kind == GROW_MKDIR    ? fs_mkdir(&FS_USER, path)
            : kind == GROW_RENAME ? fs_rename(&FS_USER, "/s", path, 0)
                                  : write_file(path, "", 0);
        scatter = ramdisk_heap_closes = false;
        ramdisk_heap = 0;
        ext4_mem_stats_t ms;
        ext4_mem_stats(&ms);
        if (ms.peak > peak)
            peak = ms.peak;
        if (e != FS_OK || fs_ext4_read_only())
            printf("  name %u: %s, read-only %d\n", i, fs_strerror(e), (int)fs_ext4_read_only());
        CHECK_EQ(e, FS_OK);
    }
    printf("  %u names: at most %zu bytes at once\n", i, peak);
    for (unsigned k = 0; k < 40 && i == names; k++) {
        snprintf(path, sizeof path, "/p/%0250u", k * 2654435761u);
        ramdisk_heap_closes = true;
        CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
        ramdisk_heap_closes = false;
        ramdisk_heap = 0;
    }
    // A group that may keep more blocks than the budget has leaves room for the next lookup.
    fs_ext4_group_set(&(fs_ext4_group_t){FS_EXT4_GROUP_SYNC, 4096, FS_EXT4_GROUP_MS, 64});
    for (unsigned k = 0; k < 60 && i == names; k++) {
        snprintf(path, sizeof path, "/p/%0250u", (100 + 37 * k) * 2654435761u);
        CHECK_EQ(fs_set_times(&FS_USER, path, fs_time_s(1700000000 + k)), FS_OK);
    }
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    scatter_apart = 0;
    ext4_mem_set_budget(0);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    large_card_done(small);
}

TEST(a_large_directory_grows_in_what_is_held_create) { large_directory(GROW_CREATE, 7300); }
TEST(a_large_directory_grows_in_what_is_held_rename) { large_directory(GROW_RENAME, 7300); }
TEST(a_large_directory_grows_in_what_is_held_mkdir)  { large_directory(GROW_MKDIR, 14300); }

// A smaller card after a larger one, without a restart: lwext4 looks for a free inode from the
// block group where it found the last. Past the smaller card's last group, every new file was "the
// card is full". (The small one here has one group.)
TEST(a_smaller_card_after_a_larger_one_takes_files) {
    ramdisk_t small = card_of(4ull << 30);
    char path[32];
    unsigned files = 0;                         // until two groups' inodes are used up
    for (; ext4_mount_fs("/")->last_inode_bg_id < 2 && files < 20000; files++) {
        snprintf(path, sizeof path, "/f%u", files);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
    }
    printf("  %u files in the first two groups\n", files);
    CHECK(files < 20000);
    fs_unmount();
    large_card_done(small);
    CHECK_EQ(write_file("/new", "x", 1), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/newdir"), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// --- remembered directories (#1331) ----------------------------------------------------------
//
// These say what must come out, with the comparison of every remembered answer off
// (fs_ext4_check_names), so that they hold by themselves. In the other tests it is on.

static fs_err_t stat_as(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st);
}

static const fs_cred_t DIR_OWNER = {.uid = 1001, .gid = 1001};
static const fs_cred_t OTHER_USER = {.uid = 1002, .gid = 1002};

// `/p`, open to everybody, with `/p/d` and the file `/p/d/f` in it, looked up a moment ago.
static void remembered_dirs(fs_ext4_group_mode_t mode) {
    setup_grouped(mode, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_BLOCKS);
    fs_ext4_check_names = false;
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/p/d"), FS_OK);
    CHECK_EQ(write_file("/p/d/f", "old", 3), FS_OK);
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_OK);
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_OK);
}

static void remembered_done(void) {
    fs_ext4_check_names = true;
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

static const fs_ext4_group_mode_t two_modes[] = { FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_OFF };

// Who may pass is asked at each use, of the user who asks now, by the rights the directory has now.
TEST(a_remembered_directory_asks_each_user) {
    for (int m = 0; m < 2; m++) {
        remembered_dirs(two_modes[m]);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/p/d", 1001, 1001), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/f"), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/p/d", 0700), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/f"), FS_ACCES);
        CHECK_EQ(stat_as(&DIR_OWNER, "/p/d/f"), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/f"), FS_ACCES);
        // The right is `/p/d`'s, also for what isn't there and on the way to a directory in it.
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/p/d/sub"), FS_OK);
        CHECK_EQ(stat_as(&FS_SYSTEM, "/p/d/sub/x"), FS_NOENT);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_ACCES);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/none"), FS_ACCES);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/.."), FS_ACCES);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/p/d", 1002, 1002), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/f"), FS_OK);
        CHECK_EQ(stat_as(&DIR_OWNER, "/p/d/f"), FS_ACCES);
        // On the way to a directory in it, remembered with the rights of `/p/d`.
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_NOENT);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/p/d", 1001, 1001), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_ACCES);
        CHECK_EQ(stat_as(&DIR_OWNER, "/p/d/sub/x"), FS_NOENT);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/p/d", 0755), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_NOENT);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/p/d", 0700), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_ACCES);
        remembered_done();
    }
}

// A damaged card: an entry typed as a file names a directory that is remembered. A mode set by that
// name is the directory's, and counts at once.
TEST(a_remembered_directory_under_a_files_name) {
    remembered_dirs(FS_EXT4_GROUP_OFF);
    CHECK_EQ(fs_mkdir(&FS_USER, "/p/d/sub"), FS_OK);
    CHECK_EQ(write_file("/p/file", "", 0), FS_OK);
    struct ext4_fs *fs = ext4_mount_fs("/");
    struct ext4_inode_ref p;
    struct ext4_dir_search_result res;
    const uint32_t d = inode_of("/p/d");
    CHECK_EQ(ext4_fs_get_inode_ref(fs, inode_of("/p"), &p), EOK);
    CHECK_EQ(ext4_dir_find_entry(&res, &p, "file", 4), EOK);
    const uint32_t was = ext4_dir_en_get_inode(res.dentry);
    ext4_dir_en_set_inode(res.dentry, d);       // in the cache: enough for the calls below
    CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_NOENT);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/p/file", 0700), FS_OK);
    CHECK_EQ(stat_as(&OTHER_USER, "/p/d/sub/x"), FS_ACCES);
    ext4_dir_en_set_inode(res.dentry, was);
    CHECK_EQ(ext4_dir_destroy_result(&p, &res), EOK);
    CHECK_EQ(ext4_fs_put_inode_ref(&p), EOK);
    remembered_done();
}

// An entry typed as a file whose inode is a directory's or a removed file's, as on a damaged card:
// no open takes it, and the directory keeps its names. One that would write makes the card
// read-only (decision 34); one that reads, or that the user has no right to, doesn't.
TEST(a_files_name_with_another_inode_is_refused) {
    static const struct { const fs_cred_t *who; unsigned flags; fs_err_t err; fs_ext4_ro_t ro; } w[] = {
        { &FS_USER, FS_O_READ, FS_CORRUPT, FS_EXT4_WRITABLE },
        { &OTHER_USER, FS_O_WRITE, FS_ACCES, FS_EXT4_WRITABLE },
        { &FS_USER, FS_O_WRITE, FS_CORRUPT, FS_EXT4_RO_DAMAGE },
        { &FS_USER, FS_O_READ | FS_O_WRITE | FS_O_CREATE | FS_O_APPEND, FS_CORRUPT, FS_EXT4_RO_DAMAGE },
        { &FS_USER, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, FS_CORRUPT, FS_EXT4_RO_DAMAGE },
        { &FS_SYSTEM, FS_O_WRITE, FS_CORRUPT, FS_EXT4_RO_DAMAGE },
    };
    for (unsigned k = 0; k < 2 * sizeof w / sizeof w[0]; k++) {
        const bool removed = k & 1;
        remembered_dirs(FS_EXT4_GROUP_OFF);
        CHECK_EQ(write_file("/p/file", "", 0), FS_OK);
        CHECK_EQ(write_file("/p/gone", "", 0), FS_OK);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, removed ? "/p/gone" : "/p/d", &st), FS_OK);
        const uint32_t other = st.id.ino;
        CHECK_EQ(fs_remove(&FS_USER, "/p/gone"), FS_OK);
        struct ext4_fs *fs = ext4_mount_fs("/");
        struct ext4_inode_ref p;
        struct ext4_dir_search_result res;
        CHECK_EQ(ext4_fs_get_inode_ref(fs, inode_of("/p"), &p), EOK);
        CHECK_EQ(ext4_dir_find_entry(&res, &p, "file", 4), EOK);
        const uint32_t was = ext4_dir_en_get_inode(res.dentry);
        ext4_dir_en_set_inode(res.dentry, other);   // in the cache: enough for the open below
        fs_file_t f;
        CHECK_EQ(fs_open(&f, w[k / 2].who, "/p/file", w[k / 2].flags), w[k / 2].err);
        CHECK_EQ(fs_ext4_read_only(), w[k / 2].ro);
        CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_OK);
        ext4_dir_en_set_inode(res.dentry, was);
        CHECK_EQ(ext4_dir_destroy_result(&p, &res), EOK);
        CHECK_EQ(ext4_fs_put_inode_ref(&p), EOK);
        fs_ext4_check_names = true;
        fs_unmount();
        CHECK_EQ(fsck(), 0);
    }
    setup();
}

// Renamed, a directory is found by its new name alone; one that takes the old name is another.
TEST(a_remembered_directory_is_renamed) {
    for (int m = 0; m < 2; m++) {
        remembered_dirs(two_modes[m]);
        CHECK_EQ(fs_rename(&FS_USER, "/p/d", "/p/e", 0), FS_OK);
        CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOPATH);
        CHECK_EQ(stat_as(&FS_USER, "/p/e/f"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_USER, "/p/d"), FS_OK);
        CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOENT);
        CHECK_EQ(stat_as(&FS_USER, "/p/e/../d/f"), FS_NOENT);
        // The directory above it: what is under it goes along.
        CHECK_EQ(stat_as(&FS_USER, "/p/e/f"), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/p", "/q", 0), FS_OK);
        CHECK_EQ(stat_as(&FS_USER, "/p/e/f"), FS_NOPATH);
        CHECK_EQ(stat_as(&FS_USER, "/q/e/f"), FS_OK);
        remembered_done();
    }
}

// `levels` directories below each other from "/", each name `len` bytes; the path into `p`.
static void deep_dirs(char *p, unsigned levels, size_t len) {
    *p = 0;
    for (unsigned i = 0; i < levels; i++) {
        size_t o = strlen(p);
        p[o] = '/';
        memset(p + o + 1, 'a' + (int)i, len);
        p[o + 1 + len] = 0;
        CHECK_EQ(fs_mkdir(&FS_USER, p), FS_OK);
    }
}

// The card reads of asking for `path` again, with the Pico 2 W's cache.
static unsigned reads_again(const char *path) {
    CHECK_EQ(stat_as(&FS_USER, path), FS_OK);
    uint64_t from = rd.reads;
    CHECK_EQ(stat_as(&FS_USER, path), FS_OK);
    return (unsigned)(rd.reads - from);
}

// How long a name and how deep a path is remembered (#1737): up to 64 bytes and 16 directories. Past
// either, each directory is read again, and the answer is as right.
TEST(remembered_directories_have_two_limits) {
    static const struct { unsigned levels; size_t len; bool kept; } c[] = {
        { 7, 25, true }, { 7, 26, true }, { 7, 64, true }, { 7, 65, false },
        { 16, 1, true }, { 17, 1, false }, { 24, 1, false },
    };
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        setup();
        char p[FS_EXT4_PATH_MAX], q[FS_EXT4_PATH_MAX];
        deep_dirs(p, c[i].levels, c[i].len);
        uint32_t blocks = rd.bd.bc->cnt;
        rd.bd.bc->cnt = 8;
        fs_ext4_check_names = false;            // its own reads aside
        unsigned n = reads_again(p);            // the last is a directory too, and counts
        printf("  %u levels, names of %u: %u reads\n", c[i].levels, (unsigned)c[i].len, n);
        CHECK(c[i].kept ? n <= 2 : n >= c[i].levels - 1);
        rd.bd.bc->cnt = blocks;
        // A right taken near the top counts below at once, and the rename of that directory too.
        size_t two = 2 * (c[i].len + 1);
        snprintf(q, sizeof q, "%.*s", (int)two, p);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, q, 0700), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, p), FS_ACCES);
        CHECK_EQ(stat_as(&FS_SYSTEM, p), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, q, 0755), FS_OK);
        CHECK_EQ(stat_as(&OTHER_USER, p), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, q, "/moved", 0), FS_OK);
        CHECK_EQ(stat_as(&FS_USER, p), FS_NOPATH);
        snprintf(q, sizeof q, "/moved%s", p + two);
        CHECK_EQ(stat_as(&FS_USER, q), FS_OK);
        remembered_done();
    }
}

// Two names of 64 bytes that differ in the last one, and one of 65 that begins as they do.
TEST(remembered_long_names_are_told_apart) {
    setup();
    fs_ext4_check_names = false;
    char name[3][72], path[sizeof name + 16];
    for (int i = 0; i < 3; i++) {
        size_t len = i < 2 ? 64 : 65;
        name[i][0] = '/';
        memset(name[i] + 1, 'n', len);
        name[i][len] = (char)('0' + i);
        name[i][len + 1] = 0;
        CHECK_EQ(fs_mkdir(&FS_USER, name[i]), FS_OK);
        snprintf(path, sizeof path, "%s/f%d", name[i], i);
        CHECK_EQ(write_file(path, "", 0), FS_OK);
    }
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < 3; i++)
            for (int f = 0; f < 3; f++) {
                snprintf(path, sizeof path, "%s/f%d", name[i], f);
                CHECK_EQ(stat_as(&FS_USER, path), f == i ? FS_OK : FS_NOENT);
            }
    remembered_done();
}

// Removed, its inode goes to whatever is made next: a file, or a directory by another name.
TEST(a_remembered_directorys_inode_is_used_again) {
    for (int m = 0; m < 2; m++) {
        for (int as_dir = 0; as_dir < 2; as_dir++) {
            remembered_dirs(two_modes[m]);
            uint32_t ino = inode_of("/p/d");
            CHECK_EQ(fs_remove(&FS_USER, "/p/d/f"), FS_OK);
            CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOENT);
            CHECK_EQ(fs_remove(&FS_USER, "/p/d"), FS_OK);
            uint32_t got = 0;
            char path[32];
            for (int i = 0; i < 8 && got != ino; i++) {
                snprintf(path, sizeof path, "/n%d", i);
                CHECK_EQ(as_dir ? fs_mkdir(&FS_USER, path) : write_file(path, "", 0), FS_OK);
                fs_stat_t st;
                CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
                got = st.id.ino;
            }
            CHECK_EQ(got, ino);                 // else the case tests nothing
            if (as_dir) {
                snprintf(path + strlen(path), 4, "/f");
                CHECK_EQ(write_file(path, "other", 5), FS_OK);
            }
            CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOPATH);
            CHECK_EQ(stat_as(&FS_USER, "/p/d"), FS_NOENT);
            CHECK_EQ(write_file("/p/d", "a file", 6), FS_OK);
            CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOTDIR);
            remembered_done();
        }
    }
}

// Another card with the same inode numbers under other names, and the first one again.
TEST(a_remembered_directory_is_of_its_card) {
    remembered_dirs(FS_EXT4_GROUP_SYNC);
    uint32_t p = inode_of("/p"), d = inode_of("/p/d");
    fs_unmount();
    uint8_t *first = malloc(IMAGE_BYTES);
    if (!first)
        exit(1);
    memcpy(first, rd.image, IMAGE_BYTES);
    memcpy(rd.image, formatted, IMAGE_BYTES);
    mount_or_die();
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOPATH);
    CHECK_EQ(fs_mkdir(&FS_USER, "/x"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/x/d"), FS_OK);
    CHECK_EQ(inode_of("/x"), p);
    CHECK_EQ(inode_of("/x/d"), d);
    CHECK_EQ(stat_as(&FS_USER, "/x/d/f"), FS_NOENT);
    fs_unmount();
    memcpy(rd.image, first, IMAGE_BYTES);
    free(first);
    mount_or_die();
    CHECK_EQ(stat_as(&FS_USER, "/x/d/f"), FS_NOPATH);
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_OK);
    remembered_done();
}

// --- an unmount whose writes fail -----------------------------------------------------------
//
// Whatever the card refused, the volume is let go: the next mount reads the card that is there.

enum { NEXT_SAME, NEXT_OTHER, NEXT_FORMAT, NEXT_N };

static const uint8_t *image_uuid(const uint8_t *image) {
    return image + 1024 + 0x68;
}

// The first card, with a file on it that is safe and changes that aren't yet.
static void before_unmount(const uint8_t *first, fs_ext4_group_mode_t mode) {
    memcpy(rd.image, first, IMAGE_BYTES);
    fs_ext4_group_set(&(fs_ext4_group_t){ mode, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS,
                                          FS_EXT4_GROUP_BLOCKS });
    mount_or_die();
    CHECK_EQ(fs_mkdir(&FS_USER, "/a/new"), FS_OK);
    CHECK_EQ(write_file("/a/new/f", "new", 3), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_USER, "/a/safe", 0600), FS_OK);
}

static void after_unmount(int next, const uint8_t *first, const uint8_t *other) {
    fs_why_t why = { 0 };
    if (next == NEXT_OTHER)
        memcpy(rd.image, other, IMAGE_BYTES);
    if (next == NEXT_FORMAT)
        CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    mount_or_die();
    CHECK_EQ(stat_as(&FS_SYSTEM, "/a/safe"), next == NEXT_SAME ? FS_OK : FS_NOPATH);
    CHECK_EQ(stat_as(&FS_SYSTEM, "/b/safe"), next == NEXT_OTHER ? FS_OK : FS_NOPATH);
    // The card takes changes, and they are there at the mount after.
    CHECK_EQ(fs_mkdir(&FS_USER, "/later"), FS_OK);
    CHECK_EQ(write_file("/later/f", "later", 5), FS_OK);
    if (next != NEXT_FORMAT)
        CHECK_EQ(fs_remove(&FS_SYSTEM, next == NEXT_SAME ? "/a/safe" : "/b/safe"), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
    if (next != NEXT_FORMAT)
        CHECK(!memcmp(image_uuid(rd.image), image_uuid(next == NEXT_SAME ? first : other), 16));
    mount_or_die();
    CHECK_EQ(stat_as(&FS_USER, "/later/f"), FS_OK);
    fs_unmount();
}

TEST(an_unmount_whose_writes_fail_lets_go) {
    setup();
    uint8_t *first = malloc(IMAGE_BYTES), *other = malloc(IMAGE_BYTES);
    if (!first || !other)
        exit(1);
    CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(write_file("/a/safe", "safe", 4), FS_OK);
    fs_unmount();
    memcpy(first, rd.image, IMAGE_BYTES);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    memcpy(rd.image + (image_uuid(rd.image) - rd.image), "another card's id", 16);
    mount_or_die();
    CHECK_EQ(fs_mkdir(&FS_USER, "/b"), FS_OK);
    CHECK_EQ(write_file("/b/safe", "safe", 4), FS_OK);
    fs_unmount();
    memcpy(other, rd.image, IMAGE_BYTES);
    CHECK(memcmp(image_uuid(first), image_uuid(other), 16) != 0);
    for (int m = 0; m < 2; m++) {
        before_unmount(first, two_modes[m]);
        uint64_t from = rd.writes;
        fs_unmount();
        const unsigned writes = (unsigned)(rd.writes - from);
        ext4_mem_stats_t held, now_held;
        ext4_mem_stats(&held);                  // what an unmounted volume holds
        CHECK(writes >= 3);
        for (unsigned k = 1; k <= writes; k++) {
            for (int c = 0; c < 2 * NEXT_N; c++) {
                before_unmount(first, two_modes[m]);
                rd.fail_write_from = rd.writes + k;
                rd.fail_write_count = c < NEXT_N ? 1 : UINT64_MAX / 2;
                fs_unmount();
                CHECK(rd.writes >= rd.fail_write_from);     // the write that fails was asked for
                rd.fail_write_from = rd.fail_write_count = 0;
                ext4_mem_stats(&now_held);
                CHECK_EQ(now_held.blocks, held.blocks);
                CHECK_EQ(ext4_umount("/"), ENODEV);         // nothing is mounted
                after_unmount(c % NEXT_N, first, other);
            }
        }
        printf("  %u writes of an unmount, each failed\n", writes);
    }
    free(first);
    free(other);
    setup();
}

// The same for a mount, of a card let go cleanly and of one with a log to replay: each of its writes
// fails in turn. Nothing is left mounted, and the next one reads the card that is there.
TEST(a_mount_whose_writes_fail_lets_go) {
    setup();
    uint8_t *first = malloc(IMAGE_BYTES), *cut = malloc(IMAGE_BYTES), *other = malloc(IMAGE_BYTES);
    if (!first || !cut || !other)
        exit(1);
    CHECK_EQ(fs_mkdir(&FS_USER, "/b"), FS_OK);
    CHECK_EQ(write_file("/b/safe", "safe", 4), FS_OK);
    fs_unmount();
    memcpy(other, rd.image, IMAGE_BYTES);
    memcpy(rd.image, formatted, IMAGE_BYTES);
    memcpy(rd.image + (image_uuid(rd.image) - rd.image), "another card's id", 16);
    mount_or_die();
    CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);
    CHECK_EQ(write_file("/a/safe", "safe", 4), FS_OK);
    fs_unmount();
    memcpy(first, rd.image, IMAGE_BYTES);
    // As a power cut leaves it: a write cut later and later, until its log is one to replay.
    bool replays = false;
    for (unsigned k = 1; k < 100 && !replays; k++) {
        memcpy(rd.image, first, IMAGE_BYTES);
        mount_or_die();
        rd.fail_write_from = rd.writes + k;
        rd.fail_write_count = UINT64_MAX / 2;
        (void)write_file("/a/more", "more", 4);
        fs_unmount();                           // read-only by then: writes nothing
        rd.fail_write_from = rd.fail_write_count = 0;
        memcpy(cut, rd.image, IMAGE_BYTES);
        mount_or_die();
        replays = fs_ext4_mount_info().recovered;
        fs_unmount();
    }
    CHECK(replays);
    ext4_mem_stats_t held, now_held;
    ext4_mem_stats(&held);
    for (int l = 0; l < 2; l++) {
        const uint8_t *card = l ? cut : first;
        memcpy(rd.image, card, IMAGE_BYTES);
        uint64_t from = rd.writes;
        mount_or_die();
        const unsigned writes = (unsigned)(rd.writes - from);
        CHECK_EQ(fs_ext4_mount_info().recovered, l == 1);
        fs_unmount();
        CHECK(writes > 0);
        unsigned refused = 0;
        for (unsigned k = 1; k <= writes; k++) {
            for (int c = 0; c < 2 * NEXT_N; c++) {
                memcpy(rd.image, card, IMAGE_BYTES);
                rd.fail_write_from = rd.writes + k;
                rd.fail_write_count = c < NEXT_N ? 1 : UINT64_MAX / 2;
                fs_why_t why = { 0 };
                const char *kind = "", *refusal = "";
                if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED) {
                    refused++;
                    ext4_mem_stats(&now_held);
                    CHECK_EQ(now_held.blocks, held.blocks);
                    CHECK_EQ(ext4_umount("/"), ENODEV);
                }
                fs_unmount();
                rd.fail_write_from = rd.fail_write_count = 0;
                after_unmount(c % NEXT_N, card, other);
            }
        }
        printf("  %u writes of a mount, each failed: %u of %u didn't mount\n", writes, refused,
               writes * 2 * NEXT_N);
    }
    free(first);
    free(cut);
    free(other);
    setup();
}

// A directory made in a group that is lost: the read-only card doesn't have it once a read has
// emptied the cache, and nothing says that it does.
TEST(a_remembered_directory_of_a_lost_group_is_gone) {
    setup_default();
    fs_ext4_check_names = false;
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/p/d"), FS_OK);
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOENT);
    card_fails_writes();
    CHECK(fs_sync_all() != FS_OK);
    card_works();
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    stat_as(&FS_USER, "/p/d/f");                // from the cache still, or from the card
    ext4_cache_drain("/");
    CHECK_EQ(stat_as(&FS_USER, "/p/d/f"), FS_NOPATH);
    fs_ext4_check_names = true;
    recover_and_check();
}

// What it is for: work on files in one directory doesn't read the way there for each. Without the
// memory a create took 29 reads, a stat 9, a read 20, a copy 49 and a removal 31; the limits lie
// between that and what it takes now (16, 0.1, 2, 22, 17), so that no exception to the forgetting
// goes unnoticed.
static double reads_each(uint64_t from, unsigned n) {
    return (double)(rd.reads - from) / n;
}

TEST(files_in_one_directory_cost_few_reads) {
    enum { N = 100 };
    setup();
    fill_big();
    sync_groups_only();
    fs_ext4_check_names = false;
    CHECK_EQ(fs_mkdir(&FS_USER, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/var/tmp"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/var/tmp/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/var/tmp/e"), FS_OK);
    uint32_t blocks = rd.bd.bc->cnt;
    rd.bd.bc->cnt = 8;                          // the Pico 2 W's cache and budget
    ext4_mem_set_budget(64u * 1024u);
    static uint8_t buf[4096];
    char path[40];
    fs_file_t f;
    size_t got;
    double each[5];
    uint64_t from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, "/var/tmp/d/file%03d.txt", i);
        CHECK_EQ(write_file(path, big, 3000), FS_OK);
    }
    each[0] = reads_each(from, N);
    CHECK_EQ(fs_sync_all(), FS_OK);
    ext4_cache_trim("/", true);
    from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, "/var/tmp/d/file%03d.txt", i);
        CHECK_EQ(stat_as(&FS_USER, path), FS_OK);
    }
    each[1] = reads_each(from, N);
    from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, "/var/tmp/d/file%03d.txt", i);
        CHECK_EQ(fs_open(&f, &FS_USER, path, FS_O_READ), FS_OK);
        CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_OK);
        CHECK_EQ(got, 3000);
        CHECK(!memcmp(buf, big, 3000));
        CHECK_EQ(fs_close(&f), FS_OK);
    }
    each[2] = reads_each(from, N);
    from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, "/var/tmp/d/file%03d.txt", i);
        CHECK_EQ(fs_open(&f, &FS_USER, path, FS_O_READ), FS_OK);
        CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        snprintf(path, sizeof path, "/var/tmp/e/file%03d.txt", i);
        CHECK_EQ(write_file(path, buf, got), FS_OK);
    }
    each[3] = reads_each(from, N);
    from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(path, sizeof path, "/var/tmp/d/file%03d.txt", i);
        CHECK_EQ(fs_remove(&FS_USER, path), FS_OK);
    }
    each[4] = reads_each(from, N);
    printf("  reads a file: create %.1f, stat %.1f, read %.1f, copy %.1f, remove %.1f\n", each[0],
           each[1], each[2], each[3], each[4]);
    CHECK(each[0] < 19);
    CHECK(each[1] < 1);
    CHECK(each[2] < 4);
    CHECK(each[3] < 25);
    CHECK(each[4] < 20);
    ext4_mem_set_budget(0);
    rd.bd.bc->cnt = blocks;
    remembered_done();
}

// What tar and unzip do for each small file: is the name there, a .part file made, written, closed
// with its date, given its mode, renamed (src/files/extract.c). It took 112 reads a file before
// directories were remembered.
TEST(an_unpacked_file_costs_few_reads) {
    enum { N = 100 };
    static const char *const dirs[] = { "/var", "/var/tmp", "/var/tmp/unpacked", "/var/tmp/unpacked/d" };
    setup();
    fill_big();
    sync_groups_only();
    fs_ext4_check_names = false;
    for (int i = 0; i < 4; i++)
        CHECK_EQ(fs_mkdir(&FS_USER, dirs[i]), FS_OK);
    uint32_t blocks = rd.bd.bc->cnt;
    rd.bd.bc->cnt = 8;                          // the Pico 2 W's cache and budget
    ext4_mem_set_budget(64u * 1024u);
    char name[64], part[72];
    fs_file_t f;
    size_t n;
    uint64_t from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(name, sizeof name, "/var/tmp/unpacked/d/file%03d.txt", i);
        snprintf(part, sizeof part, "%s.part", name);
        CHECK_EQ(stat_as(&FS_USER, name), FS_NOENT);
        CHECK_EQ(fs_open(&f, &FS_USER, part,
                         FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE), FS_OK);
        CHECK_EQ(fs_write(&f, big, 3000, &n), FS_OK);
        CHECK_EQ(fs_close_at(&f, fs_time_s(1766600000)), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_USER, part, 0644), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, part, name, 0), FS_OK);
    }
    double each = reads_each(from, N);
    printf("  %.1f reads a file\n", each);
    CHECK(each < 28);
    from = rd.reads;
    for (int i = 0; i < N; i++) {
        snprintf(name, sizeof name, "/var/tmp/unpacked/d/file%03d.txt", i);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, name, 1001, 1001), FS_OK);
        CHECK_EQ(stat_as(&FS_USER, name), FS_OK);
    }
    each = reads_each(from, N);
    printf("  %.1f reads an owner set\n", each);
    CHECK(each < 8);
    ext4_mem_set_budget(0);
    rd.bd.bc->cnt = blocks;
    remembered_done();
}

// A start lwext4 can't begin at is refused with nothing changed: a file, a removed directory's
// inode (also as Linux leaves one: still a directory, without links), a rest of more than one name.
// A directory's rename walks to its new name from the root
// whatever it is given, and so still finds that it would go into itself.
TEST(a_wrong_start_is_refused) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/p"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/p/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/gone"), FS_OK);
    CHECK_EQ(write_file("/p/f", "x", 1), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/p/f", &st), FS_OK);
    const uint32_t p = inode_of("/p"), d = inode_of("/p/d"), gone = inode_of("/gone");
    CHECK_EQ(fs_remove(&FS_USER, "/gone"), FS_OK);
    const struct ext4_walk_from bad[] = {
        { .dir = st.id.ino, .name = 3 }, { .dir = gone, .name = 3 }, { .dir = 2, .name = 1 },
    }, right = { .dir = p, .name = 3 };
    ext4_file f;
    const uint64_t writes = rd.writes;
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(ext4_fopen_from(&f, "/p/new", O_WRONLY | O_CREAT, NULL, &bad[i]), EIO);
        CHECK_EQ(ext4_fremove_from("/p/f", &bad[i]), EIO);
        CHECK_EQ(ext4_frename_from("/p/f", "/p/g", &bad[i], &right), EIO);
        CHECK_EQ(ext4_frename_from("/p/f", "/p/g", &right, &bad[i]), EIO);
    }
    CHECK_EQ(rd.writes, writes);
    CHECK_EQ(rd.bd.write_error, 0);
    set_links("/p/d", 0);
    CHECK_EQ(ext4_fopen_from(&f, "/p/d/new", O_WRONLY | O_CREAT, NULL,
                             &(struct ext4_walk_from){ d, 5 }), EIO);
    set_links("/p/d", 2);
    CHECK_EQ(ext4_frename_from("/p", "/p/d/p", NULL, &(struct ext4_walk_from){ d, 5 }), EINVAL);
    CHECK_EQ(ext4_frename_from("/p/f", "/p/g", &right, &right), EOK);
    CHECK(exists("/p/g"));
    CHECK(!exists("/p/f"));
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    recover_and_check();
}

TEST_MAIN(
    if (argc > 1 && !strcmp(argv[1], "--reserve")) {
        printf("%zu\n", measure_reserve());
        return 0;
    }
    RUN(failed_extension_keeps_position);
    RUN(the_layer_reports_ext4s_growth);
    RUN(stale_directory_size);
    RUN(a_directory_full_of_subdirectories);
    RUN(readonly_after_write_failure);
    RUN(readonly_leaves_the_readers);
    RUN(readonly_close_of_written_handle);
    RUN(readonly_reads_go_on);
    RUN(budget_refuses_at_the_start);
    RUN(the_clean_cache_is_given_back_for_the_reserve);
    RUN(soak_mix_under_the_boards_budget);
    RUN(commits_get_room_from_the_clean_cache);
    RUN(a_read_in_a_call_finds_room_in_the_clean_cache);
    RUN(the_journals_walk_is_left_alone_by_the_give_back);
    RUN(commits_that_checkpoint_under_a_tight_budget);
    RUN(budget_refuses_partway);
    RUN(long_removal_in_the_background);
    RUN(removal_directory_is_hidden);
    RUN(removal_goes_on_after_a_mount);
    RUN(full_card_removes_a_step_in_the_call);
    RUN(refused_steps_back_off);
    RUN(linked_file_is_unlinked);
    RUN(queue_goes_past_an_entry_it_cannot_cut);
    RUN(blocks_past_the_size_go_with_the_file);
    RUN(directory_with_an_odd_name_is_not_empty);
    RUN(replace_displaces_to_the_background);
    RUN(long_truncating_open_swaps);
    RUN(swap_with_files_open);
    RUN(short_or_linked_truncating_open_cuts_in_place);
    RUN(full_card_truncates_a_step_in_the_call);
    RUN(long_cut_is_refused);
    RUN(truncating_open_is_journalled);
    RUN(damage_in_a_call_that_writes);
    RUN(dotdot_by_the_path);
    RUN(listing_while_creating_gives_each_once);
    RUN(listing_end_and_places);
    RUN(listing_steps_match_a_walk_by_hand);
    RUN(listing_steps_match_when_hashes_collide);
    RUN(listing_across_leaves_that_share_a_hash);
    RUN(listing_of_a_growing_directory_without_an_index);
    RUN(listing_after_an_empty_leaf_is_used_again);
    RUN(listing_of_a_directory_made_again);
    RUN(listing_of_a_directory_made_again_as_large);
    RUN(listing_after_the_card_was_changed);
    RUN(names_only_listing_reads_no_inodes);
    RUN(card_read_failure_is_io);
    RUN(reserve_covers_a_transaction);
    RUN(each_kind_of_call_fits_its_reserve);
    RUN(volume_calls);
    RUN(the_records_block_lives_with_the_mount);
    RUN(volume_refusals);
    RUN(mount_info_says_what_the_mount_found);
    RUN(a_new_format_forgets_the_old_journal);
    RUN(partition_table);
    RUN(allocation_failures);
    RUN(group_settings_are_brought_into_range);
    RUN(grouped_appends_commit_at_the_size);
    RUN(grouped_small_files_commit_at_the_blocks);
    RUN(group_commits_at_its_age);
    RUN(sync_commits_every_handles_writes);
    RUN(close_commits_only_in_its_mode);
    RUN(sync_all_commits_with_no_handle);
    RUN(unmount_commits_the_group);
    RUN(a_call_that_does_not_join_commits_first);
    RUN(a_mode_or_owner_change_joins_the_group);
    RUN(close_as_writes_the_card_as_close_at_does);
    RUN(close_as_is_lost_or_kept_with_the_files_group);
    RUN(close_as_on_a_card_that_fails_leaves_the_mode);
    RUN(freed_blocks_wait_for_their_commit);
    RUN(a_commit_outlives_the_open_write);
    RUN(a_replace_is_one_commit);
    RUN(a_replaced_file_that_cant_be_removed);
    RUN(a_replace_that_fails_partway_takes_the_open_group);
    RUN(a_replace_on_a_short_heap);
    RUN(staged_file_is_whole_or_absent);
    RUN(a_lost_group_is_counted);
    RUN(grouped_readonly_close_of_written_handle);
    RUN(grouped_emptying_open_commits_the_group);
    RUN(grouped_emptying_open_leaves_no_checkpoint_waiting);
    RUN(grouped_emptying_open_then_another_file);
    RUN(grouped_loss_is_counted_when_the_rules_commit_fails);
    RUN(group_settings_from_the_configuration);
    RUN(a_group_short_of_the_reserve_is_committed);
    RUN(small_calls_share_commits);
    RUN(a_group_leaves_the_cache_to_the_lookups);
    RUN(a_short_heap_takes_the_cache_back_from_a_group);
    RUN(writes_share_commits_under_the_boards_budget);
    RUN(a_call_needs_no_more_than_it_holds);
    RUN(an_index_is_made_in_what_is_held);
    RUN(writes_join_a_group_that_holds_blocks);
    RUN(small_writes_keep_to_the_groups_settings);
    RUN(no_joining_call_is_refused_under_the_boards_budget);
    RUN(a_spread_file_is_removed_under_the_boards_budget);
    RUN(scattered_blocks_are_freed_under_the_boards_budget);
    RUN(a_large_scattered_directory_is_removed_under_the_boards_budget);
    RUN(a_directory_whose_flags_forbid_it_is_not_removed);
    RUN(sparse_files_are_removed_whole);
    RUN(a_move_to_the_removal_directory_needs_no_more_than_is_held);
    RUN(a_replace_in_a_group_needs_no_more_than_is_held);
    RUN(a_directory_without_an_index_asks_for_no_more);
    RUN(a_removal_in_the_call_needs_no_more_than_is_held);
    RUN(a_replaced_files_removal_needs_no_more_than_is_held);
    RUN(a_background_removal_needs_no_more_than_is_held);
    RUN(a_large_directory_grows_in_what_is_held_create);
    RUN(a_large_directory_grows_in_what_is_held_rename);
    RUN(a_large_directory_grows_in_what_is_held_mkdir);
    RUN(a_smaller_card_after_a_larger_one_takes_files);
    RUN(a_remembered_directory_asks_each_user);
    RUN(a_remembered_directory_under_a_files_name);
    RUN(a_files_name_with_another_inode_is_refused);
    RUN(a_remembered_directory_is_renamed);
    RUN(remembered_directories_have_two_limits);
    RUN(remembered_long_names_are_told_apart);
    RUN(a_remembered_directorys_inode_is_used_again);
    RUN(a_remembered_directory_is_of_its_card);
    RUN(an_unmount_whose_writes_fail_lets_go);
    RUN(a_mount_whose_writes_fail_lets_go);
    RUN(a_remembered_directory_of_a_lost_group_is_gone);
    RUN(files_in_one_directory_cost_few_reads);
    RUN(an_unpacked_file_costs_few_reads);
    RUN(a_wrong_start_is_refused);
    RUN(a_write_into_a_hole);
    RUN(a_write_into_a_hole_whose_allocation_fails);
    RUN(a_hole_without_extents_is_refused);
    RUN(a_scattered_write_fits_under_the_boards_budget);
    RUN(a_blocks_room_is_what_it_takes);
    RUN(a_write_to_a_scattered_large_card_leaves_it_writable);
    RUN(a_writes_first_new_block_after_an_old_one);
    RUN(a_write_without_the_room_for_a_block_is_refused);
    RUN(a_write_from_inside_a_block_keeps_that_part);
    RUN(long_writes_fill_a_scattered_card);
    RUN(grouped_rmdir_frees_wait_for_their_commit);
    RUN(grouped_sync_finishes_the_drivers_write);
    RUN(grouped_commit_failing_at_a_nonjoining_calls_start);
    RUN(grouped_refused_call_leaves_the_group);
    RUN(grouped_call_refused_for_room_leaves_the_group);
    RUN(grouped_one_failure_in_a_nonjoining_calls_commit);
    RUN(grouped_allocation_failures);
    RUN(small_grouped_failures);
    RUN(a_short_heap_refuses_a_call_at_its_start);
    RUN(a_failed_write_is_not_said_to_be_memory);
    RUN(a_cache_emptied_partway_is_emptied_again);
    RUN(the_heaps_reserve_is_given_back_after_a_call);
    RUN(the_heaps_reserve_is_given_back_by_a_read_only_card);
    RUN(a_listing_at_the_heaps_reserve_reads_little_twice);
    RUN(a_group_waits_for_room_but_not_before_a_reset);
    RUN(writes_share_commits_above_the_heaps_reserve);
    RUN(soak_mix_on_a_heap_that_comes_and_goes);
    RUN(random_calls_and_a_cut_on_a_changing_heap);
)
