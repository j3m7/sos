// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a mount and a listing check of what they read from the card (lib/lwext4/SOS-CHANGES.md,
// docs/design/ext4.md §5.5): the journal's start, its revoke blocks, a superblock in the log, the
// length of the log, the volume's shape after a replay, and the nodes of a directory's index. Each
// check is run both ways: what it is for is refused, in bounds (ASan) and in the end, and what a
// volume may rightly hold is taken.
//
// The logs are written here by hand, a block at a time, into the journal of a volume just
// formatted, and mounted through the file layer as a card is.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ext4.h>
#include <ext4_crc32.h>
#include <ext4_types.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"
#include "test.h"

#define IMAGE_BYTES (32u << 20)
#define MP "/mp/"
#define SEQ 7u                  // the hand-made log's first transaction

enum { DESCRIPTOR = 1, COMMIT = 2, REVOKE = 5 };
enum { SAME_UUID = 2, LAST_TAG = 8 };

static ramdisk_t rd;
static const ext4_format_params_t *params;
static uint32_t bs;
static const char *said;        // the refusal's words

static uint32_t le(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void le_put(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}
static uint32_t be(const uint8_t *p) {
    return p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24;
}
static void be_put(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * (3 - i));
}

static fs_time_t now(void) { return fs_time_s(1700000000); }
static uint32_t ticks(void) { return 0; }
static bool flush(void) { return true; }

static uint8_t *block(uint32_t n) { return rd.image + (uint64_t)n * bs; }

// The volume's block with block n of an inode of group 0, by its extents.
static uint8_t *extent_block(const uint8_t *inode, uint32_t n) {
    const uint8_t *e = inode + 0x28;
    for (;;) {
        const unsigned entries = e[2] + 256u * e[3], depth = e[6] + 256u * e[7];
        const uint8_t *next = NULL;
        for (unsigned i = 0; i < entries; i++) {
            const uint8_t *x = e + 12 + 12 * i;
            if (depth && le(x) <= n)
                next = block(le(x + 4));
            else if (!depth && n >= le(x) && n - le(x) < (unsigned)x[4] + 256u * x[5])
                return block(le(x + 8) + n - le(x));
        }
        if (!next) {
            fprintf(stderr, "no block %u in the file\n", (unsigned)n);
            exit(1);
        }
        e = next;
    }
}

static const uint8_t *inode_at(uint32_t ino) {
    return block(le(block((bs == 1024 ? 1 : 0) + 1) + 8)) + (uint64_t)(ino - 1) * 256;
}

// The volume's block that holds the journal's block n: by its extents (mkfs.ext4), or by its map
// (ext4_mkfs()): direct blocks, the single-indirect block's, then the double-indirect one's.
static uint8_t *journal(uint32_t n) {
    const uint8_t *inode = inode_at(8), *ib = inode + 0x28;
    if (le(inode + 0x20) & 0x80000)
        return extent_block(inode, n);
    if (n < 12)
        return block(le(ib + 4 * n));
    n -= 12;
    if (n < bs / 4)
        return block(le(block(le(ib + 4 * 12)) + 4 * n));
    n -= bs / 4;
    return block(le(block(le(block(le(ib + 4 * 13)) + 4 * (n / (bs / 4)))) + 4 * (n % (bs / 4))));
}

static void fresh(const ext4_format_params_t *p) {
    params = p;
    bs = p->block_size;
    static const uint8_t uuid[16] = { 0x53, 0x4f, 0x53, 0xc4 };
    CHECK(ramdisk_open(&rd, IMAGE_BYTES));
    CHECK_EQ(ext4_format(&rd.bd, p, uuid, NULL), EOK);
}

static void done(void) {
    fs_unmount();
    ramdisk_close(&rd);
}

// One block of the log, with its header, and nothing after it.
static uint8_t *logged(uint32_t n, uint32_t type, uint32_t seq) {
    uint8_t *b = journal(n);
    memset(b, 0, bs);
    be_put(b, 0xC03B3998u);
    be_put(b + 4, type);
    be_put(b + 8, seq);
    return b;
}

// The log is in use from its block `start`, as after a cut.
static void in_use(uint32_t start) {
    uint8_t *jsb = journal(0);
    be_put(jsb + 0x18, SEQ);
    be_put(jsb + 0x1C, start);
    uint8_t *sb = rd.image + 1024;
    le_put(sb + 0x60, le(sb + 0x60) | 0x0004);     // needs recovery
}

static fs_mount_t mount(fs_why_t *why) {
    fs_ext4_device_t d = { .bd = &rd.bd, .params = params, .bytes = rd.bytes,
        .read = ramdisk_shape_read, .read_ctx = &rd, .now = now, .ticks_ms = ticks,
        .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    const char *kind = "";
    said = "";
    *why = (fs_why_t){ 0 };
    return fs_mount(why, &kind, &said);
}

static void check_mounts(void) {
    fs_why_t why;
    fs_mount_t m = mount(&why);
    CHECK_EQ(m, FS_MOUNTED);
    if (m != FS_MOUNTED)
        fprintf(stderr, "no mount: %s (%d) %s\n", why.words ? why.words : "", why.code, said);
}

static void check_clean(void) {
    static char out[16384];
    int r = ramdisk_e2fsck(&rd, out, sizeof out);
    CHECK_EQ(r, 0);
    if (r)
        fprintf(stderr, "%s", out);
}

static void check_fails_eio(void) {
    fs_why_t why;
    CHECK_EQ(mount(&why), FS_MOUNT_FAILED);
    CHECK_EQ(why.code, EIO);
    CHECK(why.words && !strcmp(why.words, "the journal or the volume is damaged"));
}

// --- the journal's start ------------------------------------------------------------------------

static void starts(const ext4_format_params_t *p) {
    fresh(p);
    const uint32_t maxlen = be(journal(0) + 0x10);
    const uint32_t outside[] = { maxlen, maxlen + 1, 0x7FFFFFFFu, 0xFFFFFFFFu };
    for (size_t i = 0; i < sizeof outside / sizeof outside[0]; i++) {
        in_use(outside[i]);
        fs_why_t why;
        CHECK_EQ(mount(&why), FS_MOUNT_REFUSED);
        CHECK(strstr(said, "starts outside") != NULL);
        fs_unmount();
    }
    // Its first and last block, with no transaction there: nothing to replay.
    const uint32_t inside[] = { 1, 2, maxlen - 1 };
    for (size_t i = 0; i < sizeof inside / sizeof inside[0]; i++) {
        in_use(inside[i]);
        check_mounts();
        fs_unmount();
        check_clean();
    }
    done();
}

TEST(the_journals_start_lies_in_it) {
    starts(&ext4_format_default);
    starts(&ext4_format_small);
}

// --- revoke blocks ------------------------------------------------------------------------------

static void revokes(const ext4_format_params_t *p) {
    static const struct { int32_t from_end; uint32_t count; bool good; } cases[] = {
        { -1, 0, false }, { -1, 1, false }, { -1, 15, false }, { -1, 16, true }, { -1, 20, true },
        { 0, 0, true }, { 1, 0, false }, { 4, 0, false }, { -1, 0x80000000u, false },
        { -1, 0xFFFFFFFFu, false },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fresh(p);
        uint8_t *b = logged(1, REVOKE, SEQ);
        be_put(b + 12, cases[i].from_end < 0 ? cases[i].count : bs + (uint32_t)cases[i].from_end);
        for (uint32_t at = 16; at < bs; at += 4)
            be_put(b + at, 1000 + at);
        logged(2, COMMIT, SEQ);
        logged(3, 0, 0);
        in_use(1);
        if (cases[i].good) {
            check_mounts();
            CHECK(fs_ext4_mount_info().recovered);
            fs_unmount();
            check_clean();
        } else {
            check_fails_eio();
        }
        done();
    }
}

TEST(a_revoke_blocks_count_lies_in_it) {
    revokes(&ext4_format_default);
    revokes(&ext4_format_small);
}

// The checksum of a block of the log (crc32c, the journal's uuid first) or of its superblock.
static void sum(uint32_t n) {
    uint8_t *b = journal(n);
    const uint8_t *jsb = journal(0);
    uint8_t *at = n == 0 ? b + 0xFC : be(b + 4) == COMMIT ? b + 0x10 : b + bs - 4;
    be_put(at, 0);
    uint32_t c = n ? ext4_crc32c(EXT4_CRC32_INIT, jsb + 0x30, 16) : EXT4_CRC32_INIT;
    be_put(at, ext4_crc32c(c, b, n ? bs : 1024));
}

// With checksums a full block's count goes to its tail (Linux's) or past it (lwext4's).
TEST(a_full_revoke_block_with_checksums_is_taken) {
    for (unsigned small = 0; small < 2; small++) {
        for (unsigned less = 0; less <= 4; less += 4) {
            fresh(small ? &ext4_format_small : &ext4_format_default);
            uint8_t *b = logged(1, REVOKE, SEQ);
            be_put(b + 12, bs - less);
            for (uint32_t at = 16; at < bs - 4; at += 4)
                be_put(b + at, 1000 + at);
            logged(2, COMMIT, SEQ);
            logged(3, 0, 0);
            in_use(1);
            uint8_t *jsb = journal(0);
            be_put(jsb + 0x28, be(jsb + 0x28) | 0x10);      // journal_checksum_v3
            jsb[0x50] = 4;                                  // crc32c
            sum(0);
            sum(1);
            sum(2);
            check_mounts();
            CHECK(fs_ext4_mount_info().recovered);
            fs_unmount();
            check_clean();
            done();
        }
    }
}

// Whether the volume's own bitmap has the block free.
static bool is_free(uint32_t n) {
    const uint8_t *sb = rd.image + 1024;
    const uint32_t first = le(sb + 0x14), per = le(sb + 0x20);
    if (n < first || n >= le(sb + 4))
        return false;
    const uint8_t *gd = block(first + 1) + (uint64_t)((n - first) / per) * (sb[0xFE] + 256u * sb[0xFF]);
    const uint32_t bit = (n - first) % per;
    return !(gd[0x12] & 2) && !(block(le(gd))[bit / 8] & 1u << bit % 8);
}

// The tail of a full revoke block is its checksum, not a record: a block with that number, logged
// by the transaction before, is replayed all the same.
TEST(a_revoke_blocks_checksum_revokes_nothing) {
    fresh(&ext4_format_small);
    uint8_t *jsb = journal(0);
    be_put(jsb + 0x28, be(jsb + 0x28) | 0x10);          // journal_checksum_v3
    jsb[0x50] = 4;                                      // crc32c
    uint8_t *b = logged(4, REVOKE, SEQ + 1);
    be_put(b + 12, bs);
    // Another last record until the checksum is the number of a free block.
    uint32_t before = ext4_crc32c(ext4_crc32c(EXT4_CRC32_INIT, jsb + 0x30, 16), b, bs - 8), to = 0;
    for (uint32_t i = 1; i < 50000000u && !is_free(to); i++) {
        be_put(b + bs - 8, 0x40000000u + i);
        to = ext4_crc32c(before, b + bs - 8, 8);
    }
    CHECK(is_free(to));
    if (is_free(to)) {
        be_put(b + bs - 4, to);
        uint8_t *d = logged(1, DESCRIPTOR, SEQ);        // a tag of version 3: 16 bytes
        be_put(d + 12, to);
        be_put(d + 16, SAME_UUID | LAST_TAG);
        sum(1);
        memset(journal(2), 0x5A, bs);
        logged(3, COMMIT, SEQ);
        sum(3);
        logged(5, COMMIT, SEQ + 1);
        sum(5);
        logged(6, 0, 0);
        in_use(1);
        sum(0);
        CHECK(block(to)[0] != 0x5A);
        check_mounts();
        CHECK(fs_ext4_mount_info().recovered);
        fs_unmount();
        CHECK_EQ(block(to)[0], 0x5A);
        CHECK_EQ(block(to)[bs - 1], 0x5A);
        check_clean();
    }
    done();
}

// --- a superblock in the log ----------------------------------------------------------------------

// A transaction of one block, whose place on the volume is `to`: its content, to be changed.
static uint8_t *log_one(uint32_t to) {
    uint8_t *d = logged(1, DESCRIPTOR, SEQ);
    be_put(d + 12, to);
    be_put(d + 16, SAME_UUID | LAST_TAG);
    memcpy(journal(2), block(to), bs);
    logged(3, COMMIT, SEQ);
    logged(4, 0, 0);
    in_use(1);
    return journal(2);
}

// A log whose one block is the superblock's: block 0 or, with 1 KB blocks, block 1.
static uint8_t *log_superblock(void) {
    return bs == 1024 ? log_one(1) : log_one(0) + 1024;
}

static void same_layout(const ext4_format_params_t *p) {
    static const struct { unsigned off; uint32_t xor_bits; } cases[] = {
        { 0, 0 },
        { 0x0C, 0x00000001 },   // free blocks: counted anew by the recovery
        { 0x30, 0x00FF0000 },   // the time last written
        { 0x64, 0x00000002 },   // large_file, which Linux sets at the first such file
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fresh(p);
        uint8_t *sb = log_superblock();
        le_put(sb + cases[i].off, le(sb + cases[i].off) ^ cases[i].xor_bits);
        const uint32_t want = le(sb + 0x64);
        check_mounts();
        CHECK(fs_ext4_mount_info().recovered);
        fs_unmount();
        CHECK_EQ(le(rd.image + 1024 + 0x64), want);
        if (cases[i].off != 0x64)       // (e2fsck asks to clear a large_file bit no file needs)
            check_clean();
        done();
    }
}

TEST(a_logged_superblock_of_the_same_layout_is_replayed) {
    same_layout(&ext4_format_default);
    same_layout(&ext4_format_small);
}

static void another_layout(const ext4_format_params_t *p) {
    static const struct { unsigned off; uint32_t xor_bits; } cases[] = {
        { 0x00, 0x00000100 },   // inodes
        { 0x04, 0x01000000 },   // blocks
        { 0x14, 0x00000001 },   // first data block
        { 0x18, 0x00000001 },   // block size
        { 0x18, 0x00000004 },
        { 0x20, 0x00008000 },   // blocks per group: 0
        { 0x28, 0x00000010 },   // inodes per group
        { 0x38, 0x00000001 },   // magic
        { 0x4C, 0x00000001 },   // revision
        { 0x58, 0x00000180 },   // inode size
        { 0x5C, 0x00000004 },   // has_journal
        { 0x60, 0x00000080 },   // 64bit
        { 0x64, 0x00000400 },   // metadata_csum
        { 0xE0, 0x00000001 },   // the journal's inode
        { 0xFC, 0x00400000 },   // descriptor size
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fresh(p);
        uint8_t *sb = log_superblock();
        le_put(sb + cases[i].off, le(sb + cases[i].off) ^ cases[i].xor_bits);
        static uint8_t before[1024];
        memcpy(before, rd.image + 1024, sizeof before);
        check_fails_eio();
        CHECK(!memcmp(before, rd.image + 1024, 0x30));      // the card's own, as it was
        CHECK(!memcmp(before + 0x40, rd.image + 1024 + 0x40, 1024 - 0x40));
        done();
    }
}

TEST(a_logged_superblock_of_another_layout_ends_the_mount) {
    another_layout(&ext4_format_default);
    another_layout(&ext4_format_small);
}

// With 1 KB blocks the superblock is block 1, and block 0 is never logged.
TEST(a_logged_block_0_of_1_kb_ends_the_mount) {
    fresh(&ext4_format_small);
    log_one(0);
    check_fails_eio();
    done();
}

// --- a replay that can't write --------------------------------------------------------------------

// Each write of a mount that replays a log failed once. The mount fails and the next one replays
// the log, or it succeeds with the logged block in its place on the card, not in memory only.
static void replay_write_fails(const ext4_format_params_t *p) {
    unsigned failed = 0;
    for (uint64_t n = 1; n < 100; n++) {
        fresh(p);
        uint32_t to = IMAGE_BYTES / bs / 2;
        while (!is_free(to))
            to++;
        memset(log_one(to), 0x5A, bs);
        const uint64_t before = rd.writes;
        rd.fail_write_from = before + n;
        rd.fail_write_count = 1;
        fs_why_t why;
        const fs_mount_t m = mount(&why);
        const bool reached = rd.writes >= before + n;
        rd.fail_write_from = 0;
        if (m != FS_MOUNTED) {
            CHECK_EQ(m, FS_MOUNT_FAILED);
            CHECK_EQ(why.code, EIO);
            CHECK(why.words && !strcmp(why.words, "the card failed a read or write"));
            failed++;
            check_mounts();
        }
        CHECK_EQ(block(to)[0], 0x5A);
        CHECK_EQ(block(to)[bs - 1], 0x5A);
        fs_unmount();
        check_clean();
        done();
        if (!reached)
            break;
    }
    CHECK(failed > 1);
}

TEST(a_replay_that_cant_write_ends_the_mount) {
    replay_write_fails(&ext4_format_default);
    replay_write_fails(&ext4_format_small);
}

// The recovery alone, each of its writes failed once: every one is an error, the last, of the
// journal's superblock, too.
TEST(a_recovery_returns_every_failed_write) {
    unsigned failed = 0;
    for (uint64_t n = 1; n < 100; n++) {
        fresh(&ext4_format_default);
        uint32_t to = IMAGE_BYTES / bs / 2;
        while (!is_free(to))
            to++;
        memset(log_one(to), 0x5A, bs);
        CHECK_EQ(ext4_device_register(&rd.bd, "sd"), EOK);
        CHECK_EQ(ext4_mount("sd", MP, false), EOK);
        const uint64_t at = rd.writes + n;
        rd.fail_write_from = at;
        rd.fail_write_count = 1;
        const int r = ext4_recover(MP);
        const bool reached = rd.writes >= at;
        rd.fail_write_from = 0;
        CHECK_EQ(r, reached ? EIO : EOK);
        failed += reached;
        CHECK_EQ(ext4_umount_drop(MP), EOK);
        CHECK_EQ(ext4_device_unregister("sd"), EOK);
        ramdisk_close(&rd);
        if (!reached)
            break;
    }
    CHECK(failed >= 3);         // the block, the volume's superblock, the journal's
}

// --- a volume that has a block of the journal as its own --------------------------------------------

// A directory whose block is one of the log's, which a commit then writes: refused, or done, with
// no memory used after it is freed (ASan).
static void block_of_the_log(const ext4_format_params_t *p) {
    unsigned refused = 0;
    for (uint32_t n = 1; n <= 24; n++) {
        fresh(p);
        check_mounts();
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/d"), FS_OK);
        fs_unmount();
        // The new directory: the one inode of the first after the reserved whose links are 2.
        uint32_t ino = 11;
        const uint8_t *in;
        do
            in = inode_at(++ino);
        while (ino < 20 && !((in[1] & 0xF0) == 0x40 && in[26] == 2));
        CHECK(ino < 20);
        memcpy(journal(n), extent_block(in, 0), bs);
        le_put((uint8_t *)(uintptr_t)in + 0x28 + 12 + 8,
               (uint32_t)((uint64_t)(journal(n) - rd.image) / bs));
        fs_why_t why;
        if (mount(&why) == FS_MOUNTED) {
            const fs_err_t made = fs_mkdir(&FS_ROOT, "/d/sub"), synced = fs_sync_all();
            refused += made != FS_OK || synced != FS_OK;
        }
        done();
    }
    CHECK(refused > 0);
}

TEST(a_block_of_the_log_in_a_directory) {
    block_of_the_log(&ext4_format_default);
    block_of_the_log(&ext4_format_small);
}

// --- the shape after a replay ---------------------------------------------------------------------

TEST(what_a_replay_leaves_has_sos_shape) {
    fresh(&ext4_format_default);
    // The block with the journal's inode, its size grown past any journal SOS makes.
    uint32_t table = le(block(1) + 8);
    uint8_t *b = log_one(table);
    le_put(b + 7 * 256 + 4, 64u << 20);
    fs_why_t why;
    CHECK_EQ(mount(&why), FS_MOUNT_REFUSED);
    CHECK(strstr(said, "a journal of") != NULL);
    done();

    // The same block unchanged.
    fresh(&ext4_format_default);
    log_one(le(block(1) + 8));
    check_mounts();
    fs_unmount();
    check_clean();
    done();
}

// --- the length of the log ------------------------------------------------------------------------

// The whole journal full of blocks of one transaction that is never committed. The last one says
// that three more follow it, so that a walk goes past its start and round again.
TEST(a_log_is_walked_round_once) {
    fresh(&ext4_format_default);
    const uint32_t maxlen = be(journal(0) + 0x10);
    for (uint32_t n = 1; n < maxlen; n++)
        be_put(logged(n, REVOKE, SEQ) + 12, 16);
    in_use(2);
    check_mounts();                     // it comes back to its start: no transaction
    fs_unmount();
    check_clean();
    for (uint32_t n = 1; n < maxlen; n++)
        be_put(logged(n, REVOKE, SEQ) + 12, 16);
    uint8_t *d = logged(maxlen - 1, DESCRIPTOR, SEQ);
    for (unsigned i = 0; i < 3; i++) {
        be_put(d + 12 + 8 * i, 2000 + i);
        be_put(d + 16 + 8 * i, SAME_UUID | (i == 2 ? LAST_TAG : 0));
    }
    in_use(2);
    check_fails_eio();
    done();
}

// --- volumes and logs of e2fsprogs' making ----------------------------------------------------------

#define MKFS "mkfs.ext4 -q -F -b 4096 -I 256 -J size=4 -O ^64bit,^flex_bg,^metadata_csum," \
    "^metadata_csum_seed,^orphan_file,^huge_file,^dir_nlink,^extra_isize,^ext_attr,^resize_inode "

// The first `bytes` of a file, as a card of this size.
static bool card_from(const char *dir, const char *name, uint64_t bytes) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    params = &ext4_format_default;
    bs = 4096;
    bool ok = f && ramdisk_open(&rd, bytes) && fread(rd.image, 1, (size_t)bytes, f) == bytes;
    if (f)
        fclose(f);
    return ok;
}

// A volume grown on Linux while mounted, and the card taken out before the log was empty: the log
// holds the superblock of the grown volume, the card still the old one's sizes. Grown within its
// group, and by a group.
TEST(a_volume_grown_with_its_superblock_in_the_log) {
    static const unsigned from_mb[] = { 100, 128 };
    const char *tmp = getenv("TMPDIR");
    char dir[200], cmd[1024];
    snprintf(dir, sizeof dir, "%s/sos-ext4-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    CHECK(mkdtemp(dir) != NULL);
    for (size_t i = 0; i < sizeof from_mb / sizeof from_mb[0]; i++) {
        const unsigned to = from_mb[i] + 27 + 100 * (unsigned)i;
        snprintf(cmd, sizeof cmd, "cd '%s' && rm -f image && truncate -s 256M image && "
                 MKFS "image %uM >out 2>&1 && dd if=image of=one bs=4096 count=1 2>>out && "
                 "e2fsck -fp image >>out 2>&1 && resize2fs image %uM >>out 2>&1 && "
                 "truncate -s 256M image",    // (resize2fs cut it to the volume's size)
                 dir, from_mb[i], to);
        CHECK_EQ(system(cmd), 0);
        CHECK(card_from(dir, "image", 256u << 20));
        uint8_t old[4096];
        snprintf(cmd, sizeof cmd, "%s/one", dir);
        FILE *f = fopen(cmd, "rb");
        CHECK(f && fread(old, 1, sizeof old, f) == sizeof old);
        if (f)
            fclose(f);
        const uint32_t grown = le(rd.image + 1024 + 4);
        CHECK_EQ(grown, to * 256u);
        CHECK(le(old + 1024 + 4) < grown);
        log_one(0);
        memcpy(rd.image + 1024, old + 1024, 0x14);  // the counts: inodes, blocks, free ones
        check_mounts();
        CHECK(fs_ext4_mount_info().recovered);
        fs_unmount();
        CHECK_EQ(le(rd.image + 1024 + 4), grown);
        check_clean();
        // More blocks than the card has, with the inodes of their three groups; or inodes that
        // aren't the groups'.
        for (unsigned bad = 0; bad < 2; bad++) {
            uint8_t *sb = log_one(0) + 1024;
            if (bad == 0)
                le_put(sb + 4, (256u << 8) + 1);
            le_put(sb, bad ? le(sb) + 16 : 3 * le(sb + 0x28));
            check_fails_eio();
        }
        done();
    }
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK_EQ(system(cmd), 0);
}

// Volumes made by mkfs.ext4 with SOS's features and otherwise different options, a transaction
// written into the journal of each by debugfs: a file's block, the superblock's block and revoked
// blocks. All are mounted and replayed, and e2fsck finds nothing.
TEST(volumes_and_logs_of_e2fsprogs_are_taken) {
    static const char *const options[] = {
        "-i 262144",
        "-i 16384",
        "-N 64",
        "-i 65536 -m 0",
        "-i 262144 -E stride=16,stripe_width=64,lazy_itable_init=1,hash_seed="
            "6e6f7468-696e-4720-a865-726520616761",
        "-i 262144 -E lazy_journal_init=1,packed_meta_blocks=0 -e remount-ro -L a-label",
    };
    static const char *const logs[] = {
        "",                                             // nothing to replay
        "jo\njw -b 0 @0\njc\n",
        "jo\njw -b 9000 @0\njw -r 9000,9001,9002\njw -b 9003 @0\njc\n",
        "jo -c\njw -b 0,9000 @0\njw -b 9001 -r 9000 @0\njc\n",
    };
    const char *tmp = getenv("TMPDIR");
    char dir[200], cmd[2048];
    snprintf(dir, sizeof dir, "%s/sos-ext4-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    CHECK(mkdtemp(dir) != NULL);
    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
        for (size_t j = 0; j < sizeof logs / sizeof logs[0]; j++) {
            char script[512] = "";
            for (const char *p = logs[j]; *p; p++) {
                size_t n = strlen(script);
                if (*p == '@')
                    snprintf(script + n, sizeof script - n, "%s/block", dir), p++;
                else
                    snprintf(script + n, sizeof script - n, "%c", *p);
            }
            snprintf(cmd, sizeof cmd, "%s/script", dir);
            FILE *f = fopen(cmd, "w");
            CHECK(f && fputs(script, f) >= 0 && fclose(f) == 0);
            // The blocks written are block 0's content, twice, so any place takes them.
            snprintf(cmd, sizeof cmd,
                     "cd '%s' && rm -f image && truncate -s %u image && " MKFS "%s image "
                     ">out 2>&1 && dd if=image of=one bs=4096 count=1 2>>out && "
                     "cat one one > block && if [ -s script ]; then debugfs -w -f script image "
                     ">>out 2>&1; fi", dir, (unsigned)(64u << 20), options[i]);
            CHECK_EQ(system(cmd), 0);
            CHECK(card_from(dir, "image", 64u << 20));
            int before = test_failures;
            check_mounts();
            CHECK_EQ(fs_ext4_mount_info().recovered, *logs[j] != 0);
            fs_unmount();
            check_clean();
            if (test_failures != before)
                fprintf(stderr, "mkfs.ext4 %s, log %zu\n", options[i], j);
            done();
        }
    }
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK_EQ(system(cmd), 0);
}

// Files laid out as SOS never writes them, by e2fsprogs: holes in the middle and at the end,
// blocks that don't lie in the file's order (one right behind a run it doesn't follow), a
// range allocated and never written. Read through the layer at random places in pieces of
// many sizes, each read held to what debugfs dumps: a read that takes blocks together
// (lib/lwext4/SOS-CHANGES.md: a read across blocks) must take only those that follow each other.
TEST(files_of_other_layouts_are_read_right) {
    static const struct { const char *name; size_t size; } files[] = {
        {"sparse", 165074}, {"perm", 49852}, {"unw", 12288}, {"hend", 28677},
    };
    static const char script[] =
        "punch sparse 2 4\npunch sparse 9 9\npunch sparse 20 31\npunch hend 5 6\n"
        "setb 9000\nbmap perm 0 9000\nsetb 9001\nbmap perm 1 9001\nsetb 9005\nbmap perm 2 9005\n"
        "setb 9003\nbmap perm 3 9003\nsetb 9004\nbmap perm 4 9004\nsetb 9002\nbmap perm 5 9002\n"
        "setb 9006\nbmap perm 6 9006\nsetb 9007\nbmap perm 7 9007\nsetb 9008\nbmap perm 8 9008\n"
        "setb 9020\nbmap perm 9 9020\nsetb 9010\nbmap perm 10 9010\nsetb 9011\nbmap perm 11 9011\n"
        "setb 9012\nbmap perm 12 9012\n"
        "fallocate unw 3 9\nset_inode_field unw size 41059\n"
        "dump sparse ref_sparse\ndump perm ref_perm\ndump unw ref_unw\ndump hend ref_hend\n";
    const char *tmp = getenv("TMPDIR");
    char dir[200], cmd[1024], path[256];
    snprintf(dir, sizeof dir, "%s/sos-ext4-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    CHECK(mkdtemp(dir) != NULL);
    snprintf(cmd, sizeof cmd, "mkdir '%s/root'", dir);
    CHECK_EQ(system(cmd), 0);
    static uint8_t want[1 << 18], got[1 << 17];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        for (size_t k = 0; k < files[i].size; k++)
            want[k] = (uint8_t)(k * 7 + (k >> 8) * 13 + i + 1);
        snprintf(path, sizeof path, "%s/root/%s", dir, files[i].name);
        FILE *f = fopen(path, "wb");
        CHECK(f && fwrite(want, 1, files[i].size, f) == files[i].size && fclose(f) == 0);
    }
    snprintf(path, sizeof path, "%s/script", dir);
    FILE *f = fopen(path, "w");
    CHECK(f && fputs(script, f) >= 0 && fclose(f) == 0);
    // What the blocks that perm is given hold: each its own bytes.
    for (size_t k = 0; k < 21 * 4096; k++)
        want[k] = (uint8_t)(k * 11 + (k >> 12) * 29 + 3);
    snprintf(path, sizeof path, "%s/fill", dir);
    f = fopen(path, "wb");
    CHECK(f && fwrite(want, 1, 21 * 4096, f) == 21 * 4096 && fclose(f) == 0);
    snprintf(cmd, sizeof cmd,
             "cd '%s' && truncate -s %u image && " MKFS "-i 262144 -d root image >out 2>&1 && "
             "dd if=fill of=image bs=4096 seek=9000 conv=notrunc 2>>out && "
             "debugfs -w -f script image >>out 2>&1", dir, (unsigned)(64u << 20));
    CHECK_EQ(system(cmd), 0);
    CHECK(card_from(dir, "image", 64u << 20));
    check_mounts();
    unsigned zeros = 0;
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s/ref_%s", dir, files[i].name);
        f = fopen(path, "rb");
        size_t size = f ? fread(want, 1, sizeof want, f) : 0;
        if (f)
            fclose(f);
        CHECK_EQ(size, i == 2 ? 41059 : files[i].size);
        if (i == 1) {                       // perm's third block is the one put at 9005
            bool moved = size >= 3 * 4096;
            for (size_t k = 0; moved && k < 4096; k++) {
                size_t at = 5 * 4096 + k;
                moved = want[2 * 4096 + k] == (uint8_t)(at * 11 + (at >> 12) * 29 + 3);
            }
            CHECK(moved);
        }
        for (size_t k = 0; k + 4096 <= size; k += 4096) {   // a block of zeros: a hole, or unwritten
            size_t z = 0;
            while (z < 4096 && !want[k + z])
                z++;
            zeros += z == 4096;
        }
        fs_file_t r;
        snprintf(path, sizeof path, "/%s", files[i].name);
        CHECK_EQ(fs_open(&r, &FS_SYSTEM, path, FS_O_READ), FS_OK);
        // From each block's start, and 100 and 512 bytes into it, to a block's end and 1, 100
        // and 512 bytes past it, up to 16 blocks on.
        static const size_t in[] = {0, 100, 512}, past[] = {0, 1, 100, 512};
        unsigned wrong = 0;
        for (size_t b = 0; b * 4096 < size && !wrong; b++)
            for (size_t a = 0; a < 3 && !wrong; a++)
                for (size_t e = b + 1; e <= b + 16 && !wrong; e++)
                    for (size_t q = 0; q < 4 && !wrong; q++) {
                        size_t off = b * 4096 + in[a], len = e * 4096 + past[q] - off;
                        if (off > size)
                            continue;
                        size_t n = 0, exp = len < size - off ? len : size - off;
                        memset(got, 0xAA, len + 1);
                        if (fs_seek(&r, off) != FS_OK || fs_read(&r, got, len, &n) != FS_OK ||
                            n != exp || memcmp(got, want + off, exp) || got[exp] != 0xAA) {
                            fprintf(stderr, "%s: %zu bytes at %zu read wrong (%zu came)\n",
                                    files[i].name, len, off, n);
                            wrong++;
                        }
                    }
        CHECK_EQ(wrong, 0);
        fs_close(&r);

    }
    CHECK_EQ(zeros, 3 + 1 + 12 + 2 + 7);    // the script did what it says: holes and the range
    done();
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK_EQ(system(cmd), 0);
}

// --- a directory's index --------------------------------------------------------------------------

#define NAMES 1500

static uint8_t seen[NAMES];
static uint32_t bound;                  // a hash, and
static unsigned below;                  // how many of the names listed come before it

// A directory of long names at 1 KB blocks: an index of two levels.
static uint32_t big_directory(void) {
    fresh(&ext4_format_small);
    CHECK_EQ(ext4_device_register(&rd.bd, "sd"), EOK);
    CHECK_EQ(ext4_mount("sd", MP, false), EOK);
    CHECK_EQ(ext4_recover(MP), EOK);
    CHECK_EQ(ext4_journal_start(MP), EOK);
    CHECK_EQ(ext4_dir_mk(MP "d"), EOK);
    for (unsigned i = 0; i < NAMES; i++) {
        char path[256];
        int n = snprintf(path, sizeof path, MP "d/%04u", i);
        memset(path + n, 'x', 200);
        path[n + 200] = 0;
        ext4_file f;
        CHECK_EQ(ext4_fopen(&f, path, "wb"), EOK);
        CHECK_EQ(ext4_fclose(&f), EOK);
    }
    uint32_t ino = 0;
    struct ext4_inode inode;
    CHECK_EQ(ext4_raw_inode_fill(MP "d", &ino, &inode), EOK);
    CHECK_EQ(ext4_journal_stop(MP), EOK);
    CHECK_EQ(ext4_umount(MP), EOK);
    CHECK_EQ(ext4_device_unregister("sd"), EOK);
    return ino;
}

// The directory listed to its end or an error, each name counted.
static int list(uint32_t dir, unsigned *names) {
    CHECK_EQ(ext4_device_register(&rd.bd, "sd"), EOK);
    CHECK_EQ(ext4_mount("sd", MP, true), EOK);
    uint32_t major = 0, minor = 0, ino = 0;
    uint8_t type;
    char name[256];
    int r;
    *names = below = 0;
    memset(seen, 0, sizeof seen);
    for (bool first = true; *names <= 2 * NAMES; first = false) {
        do {                                    // EAGAIN: past many empty leaves, on from there
            r = ext4_dir_entry_after(MP, dir, first, &major, &minor, &ino, &type, name);
            first = false;
        } while (r == EAGAIN);
        if (r != EOK)
            break;
        if (name[0] == '.')
            continue;
        unsigned n = (unsigned)atoi(name);
        if (n < NAMES)
            seen[n]++;
        ++*names;
        below += major < bound;
    }
    CHECK_EQ(ext4_umount(MP), EOK);
    CHECK_EQ(ext4_device_unregister("sd"), EOK);
    return r;
}

#define ROOT_ENTRIES 0x20               // after "." and "..", and the index's own 8 bytes
#define NODE_ENTRIES 8                  // after an empty entry over the whole block

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

TEST(an_index_node_has_its_blocks_limit) {
    const uint32_t dir = big_directory();
    if ((uint64_t)(dir - 1) * 256 >= (uint64_t)le(rd.image + 1024 + 0x28) * 256) {
        fprintf(stderr, "the directory isn't in group 0\n");
        exit(1);
    }
    uint8_t *root = extent_block(inode_at(dir), 0);
    CHECK_EQ(root[0x1E], 1);            // two levels
    CHECK((root[ROOT_ENTRIES + 2] | root[ROOT_ENTRIES + 3] << 8) >= 2);
    unsigned names = 0;
    bound = le(root + ROOT_ENTRIES + 8) & ~1u;  // where the second node's names begin
    CHECK_EQ(list(dir, &names), ENOENT);        // whole, each name once
    const unsigned first_node = below;
    CHECK_EQ(names, NAMES);
    unsigned once = 0;
    for (unsigned i = 0; i < NAMES; i++)
        once += seen[i] == 1;
    CHECK_EQ(once, NAMES);

    // The second node, which a listing comes to by itself.
    uint8_t *node = extent_block(inode_at(dir), le(root + ROOT_ENTRIES + 8 + 4)) + NODE_ENTRIES;
    const unsigned limit = node[0] + 256u * node[1];
    CHECK_EQ(limit, (bs - 8) / 8);
    static const struct { int limit, count; } bad[] = {
        { 0xFFFF, 0xFFFF }, { 0xFFFF, -1 }, { 0xFFFF, 1000 }, { 1, 1 }, { -1, 0 }, { -1, 0xFFFF },
    };
    uint8_t was[4];
    memcpy(was, node, 4);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        if (bad[i].limit >= 0)
            put16(node, (unsigned)bad[i].limit);
        if (bad[i].count >= 0)
            put16(node + 2, (unsigned)bad[i].count);
        // Refused by the step that would go on to it, from the first node's last leaf.
        CHECK_EQ(list(dir, &names), EIO);
        CHECK(names > 0 && names < first_node);
        memcpy(node, was, 4);
    }
    // A limit that isn't the block's, with a count that is within both.
    put16(node, limit - 1u > (was[2] + 256u * was[3]) ? limit - 1u : limit + 1u);
    CHECK_EQ(list(dir, &names), EIO);
    CHECK(names > 0 && names < first_node);
    memcpy(node, was, 4);
    CHECK_EQ(list(dir, &names), ENOENT);
    CHECK_EQ(names, NAMES);
    done();
}

// Leaves emptied by removals stay in the index, and a listing passes over them all.
TEST(empty_leaves_are_passed_over) {
    const uint32_t dir = big_directory();
    CHECK_EQ(ext4_device_register(&rd.bd, "sd"), EOK);
    CHECK_EQ(ext4_mount("sd", MP, false), EOK);
    CHECK_EQ(ext4_recover(MP), EOK);
    CHECK_EQ(ext4_journal_start(MP), EOK);
    for (unsigned i = 0; i < NAMES; i++) {
        char path[256];
        int n = snprintf(path, sizeof path, MP "d/%04u", i);
        memset(path + n, 'x', 200);
        path[n + 200] = 0;
        CHECK_EQ(ext4_fremove(path), EOK);
    }
    CHECK_EQ(ext4_journal_stop(MP), EOK);
    CHECK_EQ(ext4_umount(MP), EOK);
    CHECK_EQ(ext4_device_unregister("sd"), EOK);
    unsigned names = 1;
    CHECK_EQ(list(dir, &names), ENOENT);
    CHECK_EQ(names, 0);

    // Every entry of the index's root names its first node: more leaves than there are blocks.
    uint8_t *root = extent_block(inode_at(dir), 0) + ROOT_ENTRIES;
    const unsigned limit = root[0] + 256u * root[1];
    for (unsigned i = 1; i < limit; i++) {
        le_put(root + 8 * i, 0xF0000000u + 2 * i);
        le_put(root + 8 * i + 4, le(root + 4));
    }
    put16(root + 2, limit);
    CHECK_EQ(list(dir, &names), EIO);
    done();
}

TEST_MAIN(
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs): these tests need it\n");
        return 1;
    }
    RUN(the_journals_start_lies_in_it);
    RUN(a_revoke_blocks_count_lies_in_it);
    RUN(a_full_revoke_block_with_checksums_is_taken);
    RUN(a_revoke_blocks_checksum_revokes_nothing);
    RUN(a_logged_superblock_of_the_same_layout_is_replayed);
    RUN(a_logged_superblock_of_another_layout_ends_the_mount);
    RUN(a_logged_block_0_of_1_kb_ends_the_mount);
    RUN(a_replay_that_cant_write_ends_the_mount);
    RUN(a_recovery_returns_every_failed_write);
    RUN(a_block_of_the_log_in_a_directory);
    RUN(what_a_replay_leaves_has_sos_shape);
    RUN(a_log_is_walked_round_once);
    RUN(a_volume_grown_with_its_superblock_in_the_log);
    RUN(volumes_and_logs_of_e2fsprogs_are_taken);
    RUN(files_of_other_layouts_are_read_right);
    RUN(an_index_node_has_its_blocks_limit);
    RUN(empty_leaves_are_passed_over);
)
