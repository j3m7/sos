// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/fs/fat/freecount.c: counting a card's free clusters feeds the watchdog at each sector read,
// over real FatFs on a sparse 64 GB image formatted as `sd format` does (exFAT): after a mount
// f_getfree() reads the bitmap. Reads outside a count don't feed it. The card's read path is
// stood in for: sdcard_long_call() and the feed at each read, as src/files/sdcard.c has them.

#include <stdint.h>
#include <string.h>

#include "ff.h"

#include "core/wdog.h"
#include "fs/fat/freecount.h"
#include "files/sdcard.h"
#include "fsck_disk.h"
#include "test.h"

static long reads, feeds;
static bool long_call;

bool sdcard_long_call(bool on) {
    bool was = long_call;
    long_call = on;
    return was;
}

void wdog_feed(void) {
    feeds++;
}

static void on_read(LBA_t sector) {
    (void)sector;
    reads++;
    if (long_call)                  // as src/files/sdcard.c's read path
        wdog_feed();
}

#define GB64 (64ull * 1024 * 1024 * 2)

// A 64 GB card formatted as `sd format` does, mounted.
static fsck_disk_t *card(void) {
    fsck_disk_t *d = fsck_disk_format(GB64, FM_EXFAT, 1, 0);
    CHECK(d != NULL);
    if (!d)
        return NULL;
    CHECK(fsck_disk_mount(d));
    return d;
}

TEST(an_exfat_count_feeds_the_watchdog_at_every_read) {
    fsck_disk_t *d = card();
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
    CHECK(reads >= 1);                          // the bitmap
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

TEST_MAIN(
    RUN(an_exfat_count_feeds_the_watchdog_at_every_read);
)
