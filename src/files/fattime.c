// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// get_fattime() with a date pinned for one FatFs call (fattime.h, #681).

#include "files/fattime.h"

#include "time/timeconv.h"

static uint32_t pinned;

bool fattime_from_unix(int64_t t, uint32_t *out) {
    // FAT's dates (1980 to 2107) before the conversion: a huge GNU base-256 mtime would wrap in
    // it and land in range (#557, F070).
    if (t < 315532800 || t > 4354819199)
        return false;
    timeconv_cal_t c;
    timeconv_to_cal(t, &c);
    if (c.year < 1980 || c.year > 2107)
        return false;
    *out = (uint32_t)(c.year - 1980) << 25 | (uint32_t)c.month << 21 | (uint32_t)c.day << 16 |
           (uint32_t)c.hour << 11 | (uint32_t)c.min << 5 | (uint32_t)c.sec / 2;
    return true;
}

void fattime_pin(uint32_t packed) {
    pinned = packed;
}

uint32_t fattime_pinned(void) {
    return pinned;
}

// Reached only through -Wl,--wrap=get_fattime, so no header declares them.
uint32_t __real_get_fattime(void);
uint32_t __wrap_get_fattime(void);

uint32_t __wrap_get_fattime(void) {
    return pinned ? pinned : __real_get_fattime();
}
