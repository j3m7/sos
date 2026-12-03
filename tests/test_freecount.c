// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/freecount.c: counting a card's free clusters feeds the watchdog at each sector read,
// over real FatFs on a sparse 64 GB image formatted as `sd format` does. FAT32 with FSInfo's
// count unknown: f_getfree() reads the whole FAT in one call (16382 sectors). exFAT after a
// mount: its bitmap. Reads outside a count don't feed it.

#include <stdint.h>
#include <string.h>

#include "ff.h"

#include "core/wdog.h"
#include "files/freecount.h"
#include "fsck_disk.h"
#include "test.h"

static long reads, feeds;

void wdog_feed(void) {
    feeds++;
}

static void on_read(void) {
    reads++;
    freecount_on_read();            // as src/files/sdcard.c's read path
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

TEST_MAIN(
    RUN(a_fat32_count_feeds_the_watchdog_at_every_read);
    RUN(an_exfat_count_feeds_the_watchdog_at_every_read);
)
