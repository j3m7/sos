// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Counting free clusters, and finding one, with the watchdog fed (files/freecount.h).

#include "files/freecount.h"

#include <stdbool.h>

#include "core/wdog.h"

static bool counting;           // core 0 only, as every FatFs call
static uint32_t fat_fed;        // FAT32 FAT reads fed since the main loop last came round

FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs) {
    counting = true;
    FRESULT fr = f_getfree(drive, nclst, fs);
    counting = false;
    return fr;
}

void freecount_on_read(const FATFS *fs, LBA_t sector) {
    if (counting) {
        wdog_feed();
        return;
    }
    // FatFs reads a FAT32 FAT one sector at a time, from its window: a FAT read is one sector.
    if (fs && fs->fs_type == FS_FAT32 && sector >= fs->fatbase &&
            sector - fs->fatbase < fs->fsize && fat_fed < fs->fsize) {
        fat_fed++;
        wdog_feed();
    }
}

void freecount_pass(void) {
    fat_fed = 0;
}
