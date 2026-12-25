// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4's block device remembers the sector its buffer holds as the device has it, so that a
// write covering that sector in part needn't read it (lib/lwext4/SOS-CHANGES.md: a sector
// written in part). Here that memory is held to the device, on a device of 64 sectors that
// can fail a read or a write: whatever happens between two writes into one sector, the second
// must send the sector as the device has it, but for its own bytes.
//
//   test_ext4_held

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <ext4_blockdev.h>
#include <ext4_errno.h>

#include "test.h"

#define SECTOR 512u
#define SECTORS 64u

static uint8_t disk[SECTORS * SECTOR];
static unsigned reads, writes;
static bool fail_read, fail_write;          // the next one fails, once

// lwext4's allocator (include/ext4_config.h), which the library alone leaves to its user.
void *ext4_user_malloc(size_t n) { return malloc(n); }
void *ext4_user_calloc(size_t n, size_t size) { return calloc(n, size); }
void *ext4_user_realloc(void *p, size_t n) { return realloc(p, n); }
void ext4_user_free(void *p) { free(p); }

static int dev_open(struct ext4_blockdev *bd) {
    (void)bd;
    return EOK;
}

// A failed read leaves bytes in the buffer that aren't the device's.
static int dev_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    reads++;
    if (fail_read) {
        fail_read = false;
        memset(buf, 0xEE, cnt * SECTOR);
        return EIO;
    }
    memcpy(buf, disk + blk * SECTOR, cnt * SECTOR);
    return EOK;
}

// A failed write leaves the device as it was.
static int dev_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    writes++;
    if (fail_write) {
        fail_write = false;
        return EIO;
    }
    memcpy(disk + blk * SECTOR, buf, cnt * SECTOR);
    return EOK;
}

EXT4_BLOCKDEV_STATIC_INSTANCE(dev, SECTOR, SECTORS, dev_open, dev_bread, dev_bwrite, dev_open, 0, 0);

static void fresh(void) {
    memset(disk, 0, sizeof disk);
    fail_read = fail_write = false;
    dev.part_offset = 0;
    dev.part_size = sizeof disk;
    CHECK_EQ(ext4_block_init(&dev), EOK);
    reads = writes = 0;
}

static int put(uint64_t off, uint8_t v, uint32_t len) {
    static uint8_t b[4 * SECTOR];
    memset(b, v, len);
    return ext4_block_writebytes(&dev, off, b, len);
}

static int put_last(uint64_t off, uint8_t v, uint32_t len) {
    static uint8_t b[4 * SECTOR];
    memset(b, v, len);
    return ext4_block_writebytes_last(&dev, off, b, len, true);
}

// The device's bytes at `off`, read through the block device: as the device has them.
static bool reads_right(uint64_t off, uint32_t len) {
    static uint8_t b[4 * SECTOR];
    return ext4_block_readbytes(&dev, off, b, len) == EOK && !memcmp(b, disk + off, len);
}

// disk[off..off+len) is all `v`.
static bool is(uint64_t off, uint8_t v, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        if (disk[off + i] != v)
            return false;
    return true;
}

// What the change is for: a sector gone on in is read once.
TEST(a_sector_gone_on_in_is_read_once) {
    fresh();
    memset(disk, 9, SECTOR);
    CHECK_EQ(put(10, 1, 10), EOK);
    CHECK_EQ(put(20, 2, 10), EOK);
    CHECK_EQ(put(30, 3, 10), EOK);
    CHECK_EQ(reads, 1);
    CHECK_EQ(writes, 3);
    CHECK(is(0, 9, 10) && is(10, 1, 10) && is(20, 2, 10) && is(30, 3, 10) && is(40, 9, SECTOR - 40));
    // Across a sector's edge: the sector it ends in is the one remembered then.
    CHECK_EQ(put(SECTOR - 4, 4, 8), EOK);       // sector 0 is held, sector 1 is read
    CHECK_EQ(reads, 2);
    CHECK_EQ(put(SECTOR + 4, 5, 8), EOK);
    CHECK_EQ(reads, 2);
    CHECK_EQ(put(40, 6, 4), EOK);               // sector 0 again: no longer the one held
    CHECK_EQ(reads, 3);
    CHECK(is(30, 3, 10) && is(40, 6, 4) && is(44, 9, SECTOR - 48) && is(SECTOR - 4, 4, 8) &&
          is(SECTOR + 4, 5, 8) && is(SECTOR + 12, 0, SECTOR - 12));
}

// A file's last bytes: zeros behind them with no read, unless the sector is held, and then
// what it holds stays.
TEST(last_bytes_need_no_read) {
    fresh();
    memset(disk, 9, sizeof disk);
    CHECK_EQ(put_last(4 * SECTOR, 1, 100), EOK);
    CHECK_EQ(reads, 0);
    CHECK(is(4 * SECTOR, 1, 100) && is(4 * SECTOR + 100, 0, SECTOR - 100) && is(5 * SECTOR, 9, SECTOR));
    CHECK_EQ(put_last(4 * SECTOR + 100, 2, 100), EOK);
    CHECK_EQ(reads, 0);
    CHECK(is(4 * SECTOR, 1, 100) && is(4 * SECTOR + 100, 2, 100) && is(4 * SECTOR + 200, 0, SECTOR - 200));
    // Beginning inside a sector that isn't held: that one is read, last or not.
    CHECK_EQ(put_last(8 * SECTOR + 100, 3, 100), EOK);
    CHECK_EQ(reads, 1);
    CHECK(is(8 * SECTOR, 9, 100) && is(8 * SECTOR + 100, 3, 100) && is(8 * SECTOR + 200, 9, SECTOR - 200));
    // From a sector's start, in the sector that is held: what it holds behind them stays.
    CHECK_EQ(put_last(8 * SECTOR, 5, 50), EOK);
    CHECK_EQ(reads, 1);
    CHECK(is(8 * SECTOR, 5, 50) && is(8 * SECTOR + 50, 9, 50) && is(8 * SECTOR + 100, 3, 100) &&
          is(8 * SECTOR + 200, 9, SECTOR - 200));
    // Whole sectors and a rest: the rest's sector isn't read.
    CHECK_EQ(put_last(16 * SECTOR, 4, 2 * SECTOR + 50), EOK);
    CHECK_EQ(reads, 1);
    CHECK(is(16 * SECTOR, 4, 2 * SECTOR + 50) && is(18 * SECTOR + 50, 0, SECTOR - 50) &&
          is(19 * SECTOR, 9, SECTOR));
}

// Another write over the remembered sector, from a buffer that isn't the device's.
TEST(another_write_over_the_sector_ends_it) {
    for (uint32_t first = 0; first < 2; first++)
        for (uint32_t n = 1; n <= 3; n++) {
            fresh();
            CHECK_EQ(put(SECTOR + 10, 1, 10), EOK);             // sector 1 held
            CHECK_EQ(put(first * SECTOR, 2, n * SECTOR), EOK);  // whole sectors, direct
            bool over = first <= 1 && first + n > 1;
            unsigned before = reads;
            CHECK_EQ(put(SECTOR + 30, 3, 10), EOK);
            CHECK_EQ(reads - before, over ? 1 : 0);
            CHECK(is(SECTOR + 10, over ? 2 : 1, 10));
            CHECK(is(SECTOR + 30, 3, 10));
            CHECK(is(SECTOR + 40, over ? 2 : 0, SECTOR - 40));
        }
}

// The write of the remembered sector fails: the buffer has bytes the device never took.
TEST(a_failed_write_of_the_sector_ends_it) {
    fresh();
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    fail_write = true;
    CHECK(put(8 * SECTOR + 30, 2, 10) != EOK);
    CHECK_EQ(put(8 * SECTOR + 50, 3, 10), EOK);
    CHECK(is(8 * SECTOR + 10, 1, 10) && is(8 * SECTOR + 30, 0, 10) && is(8 * SECTOR + 50, 3, 10));
}

// Any other write fails: what the device holds after it isn't known (here it is changed behind
// the device's back, as a write the card took in part would).
TEST(a_failed_write_elsewhere_ends_it) {
    fresh();
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    fail_write = true;
    CHECK(put(8 * SECTOR, 2, SECTOR) != EOK);
    disk[8 * SECTOR + 100] = 9;
    CHECK_EQ(put(8 * SECTOR + 20, 4, 1), EOK);
    CHECK_EQ(disk[8 * SECTOR + 100], 9);
    CHECK(is(8 * SECTOR + 10, 1, 10) && is(8 * SECTOR + 20, 4, 1));
    // The same when the failed write was of other sectors.
    fail_write = true;
    CHECK(put(20 * SECTOR, 2, 2 * SECTOR) != EOK);
    disk[8 * SECTOR + 101] = 8;
    CHECK_EQ(put(8 * SECTOR + 21, 5, 1), EOK);
    CHECK_EQ(disk[8 * SECTOR + 101], 8);
}

// A read into the buffer fails: the bytes it left there are no sector's.
TEST(a_failed_read_ends_it) {
    fresh();
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    fail_read = true;
    CHECK(put(9 * SECTOR + 10, 2, 10) != EOK);
    CHECK_EQ(put(9 * SECTOR + 30, 3, 10), EOK);
    CHECK(is(9 * SECTOR, 0, 30) && is(9 * SECTOR + 30, 3, 10) && is(9 * SECTOR + 40, 0, SECTOR - 40));
    // And the sector held before that read is not taken for held either.
    CHECK_EQ(put(8 * SECTOR + 30, 4, 10), EOK);
    CHECK(is(8 * SECTOR, 0, 10) && is(8 * SECTOR + 10, 1, 10) && is(8 * SECTOR + 30, 4, 10));
    // Nor when it is the next one written, with the failed read's bytes still in the buffer.
    fresh();
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    fail_read = true;
    CHECK(put(9 * SECTOR + 10, 2, 10) != EOK);
    CHECK_EQ(put(8 * SECTOR + 30, 4, 10), EOK);
    CHECK(is(8 * SECTOR, 0, 10) && is(8 * SECTOR + 10, 1, 10) && is(8 * SECTOR + 20, 0, 10) &&
          is(8 * SECTOR + 30, 4, 10) && is(8 * SECTOR + 40, 0, SECTOR - 40));
}

// The device let go and taken again (an unmount and a mount, a card change between them):
// taking it begins with nothing remembered.
TEST(a_new_start_ends_it) {
    fresh();
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    CHECK_EQ(ext4_block_fini(&dev), EOK);
    disk[8 * SECTOR + 100] = 7;
    CHECK_EQ(ext4_block_init(&dev), EOK);
    CHECK_EQ(put(8 * SECTOR + 30, 2, 10), EOK);
    CHECK_EQ(disk[8 * SECTOR + 100], 7);
    // ext4_block_forget(), for code that fills the buffer itself.
    disk[8 * SECTOR + 101] = 8;
    ext4_block_forget(&dev);
    CHECK_EQ(put(8 * SECTOR + 50, 3, 10), EOK);
    CHECK_EQ(disk[8 * SECTOR + 101], 8);
    CHECK_EQ(ext4_block_fini(&dev), EOK);
}

// Reads in part use the remembered sector too: a file read piece by piece goes on in the
// sector its last piece ended in.
TEST(a_read_goes_on_in_the_sector) {
    fresh();
    for (size_t i = 0; i < sizeof disk; i++)
        disk[i] = (uint8_t)(i * 7 + (i >> 9));
    CHECK(reads_right(10, 100));
    CHECK(reads_right(110, 100));
    CHECK(reads_right(210, 302));           // to the sector's end
    CHECK_EQ(reads, 1);
    CHECK(reads_right(SECTOR + 100, 3 * SECTOR));   // a part, whole sectors, a part
    CHECK_EQ(reads, 4);
    CHECK(reads_right(4 * SECTOR + 100, 50));       // goes on in the last one
    CHECK_EQ(reads, 4);
    // Written in part, then read: the sector is the one written, with no read.
    CHECK_EQ(put(8 * SECTOR + 10, 1, 10), EOK);
    unsigned before = reads;
    CHECK(reads_right(8 * SECTOR, 100));
    CHECK_EQ(reads, before);
}

// A sector read in part, then written over from another buffer, is read from the device again.
TEST(a_read_after_another_write_reads_again) {
    fresh();
    memset(disk, 9, sizeof disk);
    CHECK(reads_right(SECTOR + 10, 100));
    CHECK_EQ(put(0, 2, 3 * SECTOR), EOK);
    unsigned before = reads;
    CHECK(reads_right(SECTOR + 10, 100));
    CHECK_EQ(reads - before, 1);
    // A failed read: nothing is taken from the buffer afterwards.
    CHECK(reads_right(8 * SECTOR + 10, 100));
    static uint8_t b[SECTOR];
    fail_read = true;
    CHECK(ext4_block_readbytes(&dev, 9 * SECTOR + 10, b, 100) != EOK);
    CHECK(reads_right(9 * SECTOR + 10, 100));
    CHECK(reads_right(8 * SECTOR + 10, 100));
    fail_read = true;
    CHECK(ext4_block_readbytes(&dev, 10 * SECTOR + 10, b, 100) != EOK);
    CHECK(reads_right(9 * SECTOR + 120, 100));
    // A failed write elsewhere, and the device changed behind it.
    fail_write = true;
    CHECK(put(20 * SECTOR, 3, 2 * SECTOR) != EOK);
    disk[9 * SECTOR + 300] ^= 0xff;
    CHECK(reads_right(9 * SECTOR + 250, 100));
}

TEST_MAIN(
    RUN(a_sector_gone_on_in_is_read_once);
    RUN(last_bytes_need_no_read);
    RUN(another_write_over_the_sector_ends_it);
    RUN(a_failed_write_of_the_sector_ends_it);
    RUN(a_failed_write_elsewhere_ends_it);
    RUN(a_failed_read_ends_it);
    RUN(a_new_start_ends_it);
    RUN(a_read_goes_on_in_the_sector);
    RUN(a_read_after_another_write_reads_again);
)
