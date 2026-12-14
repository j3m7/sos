// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// get_fattime() with a date pinned for one FatFs call (fattime.h, #681).

#include "fs/fat/fattime.h"

static uint32_t pinned;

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
