// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection: see core1_mpu.h.

#include "core/core1_mpu.h"

#ifdef CORE1_MPU

#include "hardware/structs/mpu.h"
#include "hardware/sync.h"

#define MAIR_NORMAL 0xffu               // attribute 0: normal memory, write-back, as the default map

// In RAM, so that nothing is fetched between the barriers but this.
void __not_in_flash_func(core1_mpu_on)(const core1_regions_t *t) {
    mpu_hw->ctrl = 0;
    __dmb();
    mpu_hw->mair[0] = MAIR_NORMAL;
    for (unsigned i = 0; i < CORE1_REGIONS_MAX; i++) {
        mpu_hw->rnr = i;
        mpu_hw->rlar = 0;
        if (i < t->n) {
            mpu_hw->rbar = core1_region_rbar(t, i);
            mpu_hw->rlar = core1_region_rlar(t, i);
        }
    }
    mpu_hw->ctrl = M33_MPU_CTRL_PRIVDEFENA_BITS | M33_MPU_CTRL_ENABLE_BITS;
    __dsb();
    __isb();
}

void core1_mpu_off(void) {
    __dmb();
    mpu_hw->ctrl = 0;
    __dsb();
    __isb();
}

#endif
