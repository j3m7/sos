// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card files/stage.c checks it is still on (#446): for host tests that link stage.c without a
// card model, a mounted card that never changes. Weak, so a test can act out a pull (test_stage).

#include <stdbool.h>
#include <stdint.h>

#include "files/sdcard.h"

__attribute__((weak)) bool sdcard_mounted(void) {
    return true;
}

__attribute__((weak)) uint32_t sdcard_generation(void) {
    return 1;
}
