// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's free space without starving the watchdog. FatFs keeps the number of free clusters
// once it knows it (FAT32's FSInfo at mount, then each allocation); when it doesn't (exFAT after a
// mount, a FAT32 FSInfo count that is unknown or not trusted), f_getfree() counts them in one
// call, reading the whole FAT through its one-sector window: 16382 sectors on a 64 GB FAT32 card,
// about 7 s plain and more encrypted, and the main loop doesn't come round meanwhile. Each sector
// read is progress, so the watchdog is fed from the card's read path while the count runs, as
// it is from the write path while formatting.

#ifndef SOS_FREECOUNT_H
#define SOS_FREECOUNT_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"

// f_getfree(), with the watchdog fed at each sector read it makes (freecount_on_read()).
FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs);

// Called by the card's read path after each read: feeds the watchdog while freecount_get() runs.
void freecount_on_read(void);

// Sectors a count may read where it isn't worth a wait (an error being worded): exFAT's bitmap
// (a bit a cluster: 64-512 sectors on SD cards), a FAT12/16 FAT. A FAT32 FAT is 16382 sectors on
// a 64 GB card.
#define FREECOUNT_CHEAP_SECTORS 1024

// The card's free clusters into *n if FatFs keeps the count or counting reads at most
// FREECOUNT_CHEAP_SECTORS; false (*n untouched) if it would take a whole FAT32 FAT. The root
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
    // What a count reads: an entry per cluster (FAT12 1.5 bytes, FAT16 2, FAT32 4; exFAT a bit).
    uint64_t bits = fs->fs_type == FS_EXFAT ? 1 : fs->fs_type == FS_FAT12 ? 12
                  : fs->fs_type == FS_FAT16 ? 16 : 32;
    uint64_t sectors = ((uint64_t)fs->n_fatent * bits + 4095) / 4096;
    if (!known && sectors > FREECOUNT_CHEAP_SECTORS)
        return false;
    FATFS *f;
    return f_getfree("", n, &f) == FR_OK;
}
#endif

#endif
