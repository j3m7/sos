// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Counting free clusters with the watchdog fed (fs/fat/freecount.h).

#include "fs/fat/freecount.h"

#include <stdbool.h>

#include "files/sdcard.h"

FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs) {
    bool was = sdcard_long_call(true);
    FRESULT fr = f_getfree(drive, nclst, fs);
    sdcard_long_call(was);
    return fr;
}
