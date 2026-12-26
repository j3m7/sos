// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection: see core1_mpu.h.

#include "core/core1_mpu.h"

#include "core/memguard.h"

#ifdef CORE1_MPU

#include "pico.h"

#include "core/core1_statics.h"
#include "core/mpu.h"

// Written by core 1 alone, but for its place in memory; the fault handler reads it.
CORE1_PRIV static volatile bool boxed;

// The mark is up only while the box's table is: a fault between the two resets the board.
void core1_mpu_box(const core1_regions_t *t) {
    mpu_load(t);
    boxed = true;
}

bool __no_inline_not_in_flash_func(core1_mpu_boxed)(void) {
    return boxed;
}

#endif

void core1_mpu_own(void) {
#ifdef CORE1_MPU
    boxed = false;                      // after a reset of core 1 in the middle of a task it is still up
#endif
    memguard_load();
}
