// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The lwext4 backend (src/fs/fs_ext4.c) where test_fs_layer.c's shared tests don't reach it,
// through the layer on an ext4 RAM disk (tests/ext4_ramdisk.c):
//   - read-only after an error (decisions 32 and 34): a card that fails its writes, every
//     allocation of a spread of calls failed in turn, a later transaction refused by the budget,
//     damage found by a call that writes. While read-only, writes are FS_ROFS, reads go on (or
//     say FS_ROFS once only dirty blocks are cached), a written handle closes with FS_ROFS, and
//     the unmount writes nothing; the next mount's recovery leaves a volume e2fsck calls clean;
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
#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_types.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#include "test.h"

#define IMAGE_BYTES (16u << 20)

static ramdisk_t rd;
static uint8_t *formatted;
static int64_t clock_now = 1700000000;

static int64_t now(void) {
    return clock_now;
}

static fs_ext4_device_t device(const ext4_format_params_t *p) {
    return (fs_ext4_device_t){
        .bd = &rd.bd,
        .params = p,
        .bytes = IMAGE_BYTES,
        .read = ramdisk_shape_read,
        .read_ctx = &rd,
        .now = now,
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
}

// A freshly formatted card, mounted, nothing failing.
static void setup(void) {
    ext4_mem_set_budget(0);
    ramdisk_alloc_fail_at = 0;
    rd.fail_write_from = rd.fail_write_count = 0;
    if (!formatted) {
        if (!ramdisk_open(&rd, IMAGE_BYTES))
            exit(1);
        fs_ext4_device_t d = device(&ext4_format_default);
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
        fs_ext4_device_t d = device(&ext4_format_default);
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
}

// While read-only: the calls that write are FS_ROFS and change nothing.
static void writes_refused(void) {
    fs_file_t f;
    CHECK_EQ(fs_mkdir(&FS_USER, "/ro-dir"), FS_ROFS);
    CHECK_EQ(fs_open(&f, &FS_USER, "/ro-new", FS_O_WRITE | FS_O_CREATE), FS_ROFS);
    CHECK_EQ(fs_set_times(&FS_USER, "/", 1600000000), FS_ROFS);
    CHECK(!exists("/ro-dir"));
}

// --- read-only after an error ---------------------------------------------------------------

// A card that stops taking writes in the middle of a call: the call fails, the card is
// read-only, and the unmount writes nothing. Here the failure is the commit's: the failed
// transaction's records hold 7 of the cache's 8 blocks and the 8th is dirty, so a read that
// needs another block can't make room without a write, and says FS_ROFS (decision 32: "once
// only dirty blocks are left, reads fail with FS_ROFS too"). readonly_reads_go_on has a failure
// that leaves the cache free.
TEST(readonly_after_write_failure) {
    setup();
    CHECK_EQ(write_file("/a", "kept", 4), FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);
    card_fails_writes();
    fs_err_t err = fs_mkdir(&FS_USER, "/d");
    CHECK(err != FS_OK);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
    card_works();                               // the card is fine again: still read-only
    writes_refused();
    fs_file_t f;
    fs_stat_t st;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_ROFS);
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_ROFS);
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);                // no journal stop, no flush, no superblock
    recover_and_check();
    mount_or_die();
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.size, 4);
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

static void prep_files(void) {
    fill_big();
    CHECK_EQ(write_file("/f", big, 200u << 10), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(write_file("/d/g", "g", 1), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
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
    return fs_set_times(&FS_USER, "/d/g", 1500000000);
}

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
};

// Every allocation of each call above failed in turn (decision 32's sweep, through the layer).
// A call that left the device refusing writes failed (never FS_OK), the card is read-only, its
// unmount writes nothing, and the next mount's recovery leaves a clean volume. One that didn't
// says FS_NOMEM, or got by, and the card is writable and clean.
TEST(allocation_failures) {
    unsigned cases = 0, read_only = 0;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        setup();
        ops[i].prep();
        uint64_t before = ramdisk_allocs;
        CHECK_EQ(ops[i].run(), FS_OK);
        uint64_t allocs = ramdisk_allocs - before;
        for (uint64_t k = 1; k <= allocs; k++) {
            setup();
            ops[i].prep();
            ramdisk_alloc_fail_at = ramdisk_allocs + k;
            fs_err_t err = ops[i].run();
            ramdisk_alloc_fail_at = 0;
            cases++;
            if (fs_ext4_read_only() != FS_EXT4_WRITABLE) {
                read_only++;
                CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_WRITE_ERROR);
                if (err == FS_OK)
                    fprintf(stderr, "%s, allocation %llu: FS_OK while read-only\n", ops[i].name,
                            (unsigned long long)k);
                CHECK(err != FS_OK);
                writes_refused();
                uint64_t writes = rd.writes;
                fs_unmount();
                CHECK_EQ(rd.writes, writes);
                recover_and_check();
            } else {
                if (err != FS_OK && err != FS_NOMEM)
                    fprintf(stderr, "%s, allocation %llu: %s\n", ops[i].name,
                            (unsigned long long)k, fs_strerror(err));
                CHECK(err == FS_OK || err == FS_NOMEM);
                CHECK_EQ(fs_mkdir(&FS_USER, "/after"), FS_OK);
                fs_unmount();
                CHECK_EQ(fsck(), 0);
            }
        }
    }
    printf("  allocation failures: %u cases, %u left the card read-only\n", cases, read_only);
}

// --- the budget (decision 33) ---------------------------------------------------------------

static size_t held(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    return s.now;
}

TEST(budget_refuses_at_the_start) {
    setup();
    ext4_mem_set_budget(held() + FS_EXT4_RESERVE - 1);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOMEM);
    CHECK_EQ(write_file("/f", "x", 1), FS_NOMEM);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_WRITABLE);    // nothing had changed
    CHECK(!exists("/d"));
    CHECK(!exists("/f"));
    ext4_mem_set_budget(held() + FS_EXT4_RESERVE);      // exactly the reserve: it starts
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    ext4_mem_set_budget(0);
    CHECK_EQ(write_file("/f", "x", 1), FS_OK);
    fs_unmount();
    CHECK_EQ(fsck(), 0);
}

// A later transaction of a call refused: the call's work is part done, which is a failure
// inside it, and the card read-only. A 3 MB removal runs in 1 MB steps, a transaction each.
static int (*backend_hook)(void);
static unsigned hook_calls;

static int refuse_second(void) {
    if (++hook_calls == 2)
        ext4_mem_set_budget(1);
    return backend_hook();
}

TEST(budget_refuses_partway) {
    setup();
    static uint8_t mb3[3u << 20];
    memset(mb3, 0x5A, sizeof mb3);
    CHECK_EQ(write_file("/big", mb3, sizeof mb3), FS_OK);
    backend_hook = ext4_trans_start_hook;
    ext4_trans_start_hook = refuse_second;
    hook_calls = 0;
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_NOMEM);
    ext4_trans_start_hook = backend_hook;
    ext4_mem_set_budget(0);
    CHECK(hook_calls >= 2);
    CHECK_EQ(fs_ext4_read_only(), FS_EXT4_RO_REFUSED_PARTWAY);
    writes_refused();
    uint64_t writes = rd.writes;
    fs_unmount();
    CHECK_EQ(rd.writes, writes);
    recover_and_check();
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
    STEP(fs_set_times(&FS_USER, "/w/d4", 1600000000));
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

// --- the volume -----------------------------------------------------------------------------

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

    // A mount: a new card id each time; the files are there.
    fs_card_t before = fs_card_id();
    fs_unmount();
    CHECK_EQ(fs_card_id(), 0);
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    CHECK(why.words != NULL);
    const char *kind = "", *refusal = "x";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    CHECK(!strcmp(kind, "ext4"));
    CHECK(!strcmp(refusal, ""));
    CHECK(fs_card_id() != 0 && fs_card_id() != before);
    CHECK(exists("/f"));

    // A format empties it, and leaves it unmounted.
    fs_unmount();
    CHECK_EQ(fs_format(NULL, 0, &why), FS_OK);
    CHECK_EQ(fs_card_id(), 0);
    mount_or_die();
    CHECK(!exists("/f"));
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
    fs_ext4_device_t d = device(&ext4_format_default);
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

TEST_MAIN(
    if (argc > 1 && !strcmp(argv[1], "--reserve")) {
        printf("%zu\n", measure_reserve());
        return 0;
    }
    RUN(readonly_after_write_failure);
    RUN(readonly_close_of_written_handle);
    RUN(readonly_reads_go_on);
    RUN(budget_refuses_at_the_start);
    RUN(budget_refuses_partway);
    RUN(truncating_open_is_journalled);
    RUN(damage_in_a_call_that_writes);
    RUN(card_read_failure_is_io);
    RUN(reserve_covers_a_transaction);
    RUN(volume_calls);
    RUN(volume_refusals);
    RUN(allocation_failures);
)
