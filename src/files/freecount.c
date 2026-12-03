// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Counting free clusters with the watchdog fed (files/freecount.h).

#include "files/freecount.h"

#include <stdbool.h>

#include "core/wdog.h"

static bool counting;           // core 0 only, as every FatFs call

FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs) {
    counting = true;
    FRESULT fr = f_getfree(drive, nclst, fs);
    counting = false;
    return fr;
}

void freecount_on_read(void) {
    if (counting)
        wdog_feed();
}
