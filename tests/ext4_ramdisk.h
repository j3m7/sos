// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A block device for lwext4 in memory, for the host tests of docs/design/ext4.md §9 (phase 1):
// 512-byte sectors, as the card's; reads and writes counted; and a hook that sees every write,
// with which the cut test (test_ext4_cuts.c) records them.

#ifndef SOS_TEST_EXT4_RAMDISK_H
#define SOS_TEST_EXT4_RAMDISK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ext4_blockdev.h>

typedef struct {
    struct ext4_blockdev bd;
    struct ext4_blockdev_iface iface;
    uint8_t ph_buf[512];
    uint8_t *image;
    uint64_t bytes;
    uint64_t reads, writes;     // calls to bread and bwrite since ramdisk_open()
    // Write commands as the card would see them, by the SD driver's rule (lib/sdcard: a write of
    // several sectors that begins where the last one ended goes on in the open command; a
    // write of one sector is always a command of its own; a read ends the open command). A
    // sync ends it too, which a RAM disk doesn't see: the card gets this many or more.
    uint64_t commands;
    uint64_t open_at;           // where the open command goes on, 0: none open
    // Called for each write before it lands, with its first sector, count and data.
    void (*on_write)(void *ctx, uint64_t sector, uint32_t count, const void *buf);
    void *on_write_ctx;
    // Write faults: the writes numbered fail_write_from to fail_write_from + fail_write_count - 1
    // (counted as `writes`, from 1) fail with EIO and change nothing. 0: none.
    uint64_t fail_write_from, fail_write_count;
    uint64_t fail_read_from, fail_read_count;       // the same of the reads
    // After ramdisk_keep(): the image as it was then, the 4 KB pieces written since (a bit each),
    // and the file e2fsck reads (the kept image, with the written pieces as of its last run).
    uint8_t *kept, *written;
    int kept_fd;
    // After ramdisk_mark(): the image as it was then, the pieces in which it differs from the
    // kept one, and whether it is still good (a put-back ends it).
    uint8_t *mark, *marked;
    bool mark_good;
    uint8_t *mark_whole;        // SOS_RAMDISK_VERIFY: a whole copy of the image at the mark
} ramdisk_t;

// A zeroed image of `bytes` (a multiple of 512). The test registers rd->bd with lwext4.
bool ramdisk_open(ramdisk_t *rd, uint64_t bytes);
// The same over an image the caller owns (not freed by ramdisk_close()).
void ramdisk_wrap(ramdisk_t *rd, uint8_t *image, uint64_t bytes);
void ramdisk_close(ramdisk_t *rd);
// For a test that puts the same image back many times (fs_mem_ext4.c's reset). ramdisk_keep()
// takes the image as it is now; ramdisk_put_back() makes the image that one again. Between the
// two, every write through the device is noted by its 4 KB pieces, so that putting back, and
// saving the image for e2fsck, cost what was written and not the image's size. The image changes
// only through the device, or to bytes it held since ramdisk_keep() in a piece the device wrote
// since (a recorded write played again): anything else needs a ramdisk_put_back() first.
// With SOS_RAMDISK_VERIFY set in the environment, the short cuts are held to whole copies, and a
// difference stops the run: before each put-back, mark, return to the mark and e2fsck run, no
// piece differs from the kept image unless a write was noted for it; at each e2fsck run, its
// file is the whole image; after each return to the mark, the image is a whole copy taken at
// the mark. false: no memory or no file (the image must be whole 32 KB).
bool ramdisk_keep(ramdisk_t *rd);
void ramdisk_put_back(ramdisk_t *rd);
// A second point to go back to, after ramdisk_keep() (the start of a record of writes, for the
// power cuts): ramdisk_mark() takes the image as it is now, ramdisk_to_mark() makes the image
// that one again, any number of times until the next put-back, which ends the mark. Both cost
// what was written since ramdisk_keep(). false: no memory.
bool ramdisk_mark(ramdisk_t *rd);
void ramdisk_to_mark(ramdisk_t *rd);

// `e2fsck -fn` over a copy of the image: its exit status (0 clean, 4 errors left uncorrected,
// 8 operational error), or -1 when it couldn't be run (a full $TMPDIR, say). With `out`
// set, its output goes there, or why it wasn't run.
// Where e2fsck finds nothing, SOS's own check (files/fscheck.h) must find nothing either, on
// every image of every test: else RAMDISK_CHECK_DISAGREES, with what it said in `out`.
#define RAMDISK_CHECK_DISAGREES 100
int ramdisk_e2fsck(const ramdisk_t *rd, char *out, size_t out_len);
// Is e2fsck on this machine? The tests that need it say so when it isn't.
bool ramdisk_have_e2fsck(void);

// SOS's own check over the image: the problems it found, or -1 when it refused it or didn't
// finish. With `out` set, its lines go there (or why it refused). The full check, unless
// ramdisk_check_light is set.
extern bool ramdisk_check_light;
int ramdisk_check(const ramdisk_t *rd, bool force, char *out, size_t out_len);

// The allocator's backend (src/fs/ext4_mem.h) in the tests: every allocation counted in
// ramdisk_allocs, and the one that makes it ramdisk_alloc_fail_at (0: none) fails.
extern uint64_t ramdisk_allocs;
extern uint64_t ramdisk_alloc_fail_at;
// ext4_mem_raw_sram() here: the PSRAM pool's free bytes, 0 (the default) as a board without one,
// where every big block lands in SRAM.
extern size_t ramdisk_pool_free;
// The heap behind the allocator, 0 (the default) without an end: its bytes, those held of it, and
// what big blocks leave free unless they may use the reserve. ramdisk_heap_runs: how many big
// blocks can be held at once whatever the bytes, as on a heap in pieces (0: no limit).
extern size_t ramdisk_heap, ramdisk_heap_used, ramdisk_heap_reserve;
extern unsigned ramdisk_heap_runs, ramdisk_heap_bigs;
// A request of exactly this many bytes finds no room, and isn't counted in ramdisk_allocs; 0: none.
extern size_t ramdisk_refuse;
// Another user of the heap takes all that is left as soon as a call may have changed something
// (ext4_mem_admitted), until its end: it has only what was held for it.
extern bool ramdisk_heap_closes;

// The shape check's reader over the image (ext4_shape_read_fn).
bool ramdisk_shape_read(void *ctx, uint64_t off, void *buf, size_t len);

#endif
