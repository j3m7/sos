// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's free space without starving the watchdog. FatFs keeps the number of free clusters
// once it knows it; after a mount it doesn't (exFAT keeps no count on the card), and f_getfree()
// counts them in one call, reading the allocation bitmap through its one-sector window: a bit a
// cluster, 64-512 sectors on SD cards, more on larger ones, and more slowly encrypted. Each sector
// read is progress, so the watchdog is fed from the card's read path while the count runs, as it
// is from the write path while formatting.

#ifndef SOS_FREECOUNT_H
#define SOS_FREECOUNT_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"

// f_getfree(), with the watchdog fed at each sector read it makes (freecount_on_read()).
FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs);

// Called by the card's read path after each read FatFs makes: feeds the watchdog while
// freecount_get() runs.
void freecount_on_read(void);

// Sectors a count may read where it isn't worth a wait (an error being worded): the bitmap of
// an SD card up to 128 GB or so.
#define FREECOUNT_CHEAP_SECTORS 1024

// The card's free clusters into *n if FatFs keeps the count or counting reads at most
// FREECOUNT_CHEAP_SECTORS; false (*n untouched) if it would read more. The root
// directory names the volume (it takes no lock slot). Inline, for files.c's test builds over the
// FatFs stand-ins (tests/stubs/ff.h, no FF_DEFINED): they don't model free space, never known.
#ifndef FF_DEFINED
static inline bool freecount_cheap(DWORD *n) {
    (void)n;
    return false;
}
#else
static inline bool freecount_cheap(DWORD *n) {
    DIR d;
    if (f_opendir(&d, "/") != FR_OK)
        return false;
    FATFS *fs = d.obj.fs;
    f_closedir(&d);
    DWORD clusters = fs->n_fatent - 2;
    bool known = fs->free_clst <= clusters;
    // What a count reads: the bitmap, a bit a cluster.
    uint64_t sectors = ((uint64_t)fs->n_fatent + 4095) / 4096;
    if (!known && sectors > FREECOUNT_CHEAP_SECTORS)
        return false;
    FATFS *f;
    return f_getfree("", n, &f) == FR_OK;
}
#endif

#endif
