// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection: see core1_mpu.h.

#include "core/core1_mpu.h"

#ifdef CORE1_MPU

#include "hardware/structs/mpu.h"
#include "hardware/sync.h"

#include "core/mpu.h"

void core1_mpu_on(const core1_regions_t *t) {
    mpu_load(t);
}

void core1_mpu_off(void) {
    __dmb();
    mpu_hw->ctrl = 0;
    __dsb();
    __isb();
}

#endif
