// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/freecount.c: counting a card's free clusters feeds the watchdog at each sector read,
// over real FatFs on a sparse 64 GB image formatted as `sd format` does. FAT32 with FSInfo's
// count unknown: f_getfree() reads the whole FAT in one call (16382 sectors). exFAT after a
// mount: its bitmap. Reads outside a count don't feed it, except FAT32 FAT reads: finding a free
// cluster can walk the whole FAT inside one f_write() or f_mkdir(), and those are fed, up to one
// FAT's worth each time the main loop comes round.

#include <stdint.h>
#include <string.h>

#include "ff.h"

#include "core/wdog.h"
#include "files/freecount.h"
#include "fsck_disk.h"
#include "test.h"

static long reads, feeds, fat_reads;

void wdog_feed(void) {
    feeds++;
}

static void on_read(LBA_t sector) {
    const FATFS *fs = fsck_disk_fs();
    reads++;
    if (fs->fs_type == FS_FAT32 && sector >= fs->fatbase && sector < fs->fatbase + fs->fsize)
        fat_reads++;
    freecount_on_read(fs, sector);  // as src/files/sdcard.c's read path
}

#define GB64 (64ull * 1024 * 1024 * 2)

// A 64 GB card formatted as `fmt`; for FAT32, FSInfo's free count set to unknown.
static fsck_disk_t *card(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(GB64, fmt, 1, 0);
    CHECK(d != NULL);
    if (!d)
        return NULL;
    CHECK(fsck_disk_mount(d));
    LBA_t vol = fsck_disk_fs()->volbase;
    fsck_disk_unmount();
    if (fmt == FM_FAT32) {
        uint8_t s[512];
        fsck_disk_get(d, vol + 1, s);           // FSInfo: after the boot sector
        memset(s + 488, 0xFF, 4);               // FSI_Free_Count: unknown
        fsck_disk_put(d, vol + 1, s);
    }
    CHECK(fsck_disk_mount(d));
    return d;
}

static void count_is_fed(BYTE fmt, long at_least) {
    fsck_disk_t *d = card(fmt);
    if (!d)
        return;
    fsck_disk_on_read = on_read;
    FILINFO fi;
    reads = feeds = 0;
    CHECK(f_stat("/nothing-here", &fi) == FR_NO_FILE);     // a read, not a count
    CHECK(reads > 0);
    CHECK_EQ(feeds, 0);

    reads = feeds = 0;
    DWORD n;
    FATFS *fs;
    CHECK_EQ(freecount_get("", &n, &fs), FR_OK);
    CHECK(reads >= at_least);
    CHECK_EQ(feeds, reads);                     // every read of the count fed it
    CHECK(n > (fs->n_fatent - 2) / 2 && n <= fs->n_fatent - 2);   // an empty card: most free

    reads = feeds = 0;
    CHECK_EQ(freecount_get("", &n, &fs), FR_OK); // kept now: no reads
    CHECK_EQ(reads, 0);
    CHECK(f_stat("/nothing-here", &fi) == FR_NO_FILE);
    CHECK_EQ(feeds, 0);                         // not after the count

    fsck_disk_on_read = NULL;
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(a_fat32_count_feeds_the_watchdog_at_every_read) {
    count_is_fed(FM_FAT32, 16000);              // the whole FAT: 16382 sectors at 64 GB
}

TEST(an_exfat_count_feeds_the_watchdog_at_every_read) {
    count_is_fed(FM_EXFAT, 1);                  // the bitmap
}

// A 64 GB FAT32 card whose every cluster is in use but `free_at` (0: none), with FSInfo's count
// `fsi_free` and its next-free hint `free_at` (or the middle): FatFs looks for a free cluster
// from the hint on, round the whole FAT.
static fsck_disk_t *full_card(bool one_free, uint32_t fsi_free, long *walk) {
    fsck_disk_t *d = fsck_disk_format(GB64, FM_FAT32, 1, 0);
    CHECK(d != NULL);
    if (!d)
        return NULL;
    CHECK(fsck_disk_mount(d));
    FATFS *fs = fsck_disk_fs();
    LBA_t vol = fs->volbase, fat = fs->fatbase;
    DWORD n = fs->n_fatent, hint = n / 2, fsize = fs->fsize;
    *walk = (long)((n - 1) / 128 + 1);                  // the FAT sectors that hold entries
    fsck_disk_unmount();
    uint8_t s[512];
    for (DWORD sec = 0; sec < fsize; sec++) {
        fsck_disk_get(d, fat + sec, s);
        for (DWORD i = 0; i < 128; i++) {
            DWORD c = sec * 128 + i;
            if (c < 2 || c >= n)
                continue;
            uint32_t v = one_free && c == hint ? 0 : 0x0FFFFFFF;
            memcpy(s + i * 4, &v, 4);                   // little-endian, as the target
        }
        fsck_disk_put(d, fat + sec, s);
    }
    fsck_disk_get(d, vol + 1, s);                       // FSInfo
    memcpy(s + 488, &fsi_free, 4);                      // FSI_Free_Count
    memcpy(s + 492, &hint, 4);                          // FSI_Nxt_Free
    fsck_disk_put(d, vol + 1, s);
    CHECK(fsck_disk_mount(d));
    CHECK_EQ(fsck_disk_fs()->free_clst, fsi_free);
    return d;
}

// The only free cluster is FatFs's hint, which it checks last: a 1-byte write walks the whole
// FAT, and each of its FAT reads feeds the watchdog; its other reads don't.
TEST(a_write_that_walks_the_whole_fat_feeds_the_watchdog) {
    long walk;
    fsck_disk_t *d = full_card(true, 1, &walk);
    if (!d)
        return;
    fsck_disk_on_read = on_read;
    freecount_pass();
    reads = feeds = fat_reads = 0;
    FIL f;
    UINT bw = 0;
    CHECK_EQ(f_open(&f, "/x", FA_WRITE | FA_CREATE_NEW), FR_OK);
    CHECK_EQ(f_write(&f, "x", 1, &bw), FR_OK);
    CHECK_EQ(bw, 1);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK(fat_reads >= walk);                           // the whole FAT: 16382 sectors at 64 GB
    CHECK_EQ(feeds, fat_reads);
    CHECK(reads > fat_reads);                           // the directory too, not fed
    fsck_disk_on_read = NULL;
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// FatFs's count says 5 free and the FAT has none: a write and a mkdir each walk the whole FAT.
// The first walk is fed; a second in the same main-loop pass isn't; after the main loop comes
// round, one is fed again.
TEST(fat_walks_are_fed_one_fat_a_pass) {
    long walk;
    fsck_disk_t *d = full_card(false, 5, &walk);
    if (!d)
        return;
    fsck_disk_on_read = on_read;
    freecount_pass();
    FIL f;
    UINT bw = 1;
    CHECK_EQ(f_open(&f, "/x", FA_WRITE | FA_CREATE_NEW), FR_OK);
    reads = feeds = fat_reads = 0;
    CHECK_EQ(f_write(&f, "x", 1, &bw), FR_OK);
    CHECK_EQ(bw, 0);                                    // the card is full
    CHECK(fat_reads >= walk);
    CHECK_EQ(feeds, fat_reads);
    CHECK_EQ(fsck_disk_fs()->free_clst, 5);             // still stale: the next one walks again
    reads = feeds = fat_reads = 0;
    CHECK(f_mkdir("/d") != FR_OK);
    CHECK(fat_reads >= walk);
    CHECK(feeds < 16);                                  // the pass's FAT's worth is spent
    freecount_pass();
    reads = feeds = fat_reads = 0;
    bw = 1;
    CHECK_EQ(f_write(&f, "x", 1, &bw), FR_OK);
    CHECK_EQ(bw, 0);
    CHECK(fat_reads >= walk);
    CHECK_EQ(feeds, fat_reads);
    f_close(&f);
    fsck_disk_on_read = NULL;
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST_MAIN(
    RUN(a_fat32_count_feeds_the_watchdog_at_every_read);
    RUN(an_exfat_count_feeds_the_watchdog_at_every_read);
    RUN(a_write_that_walks_the_whole_fat_feeds_the_watchdog);
    RUN(fat_walks_are_fed_one_fat_a_pass);
)
