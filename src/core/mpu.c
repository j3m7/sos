// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The memory protection unit's registers: see mpu.h.

#include "core/mpu.h"

#include "hardware/structs/mpu.h"
#include "hardware/sync.h"

#define MAIR_NORMAL 0xffu               // attribute 0: normal memory, write-back, as the default map
#define CTRL_ON (M33_MPU_CTRL_PRIVDEFENA_BITS | M33_MPU_CTRL_ENABLE_BITS)

// In RAM, so that nothing is fetched between the barriers but this.
void __not_in_flash_func(mpu_load)(const core1_regions_t *t) {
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
    mpu_hw->ctrl = CTRL_ON;             // off in the hard fault handler (HFNMIENA clear)
    __dsb();
    __isb();
}

bool mpu_holds(const core1_regions_t *t) {
    uint32_t irqs = save_and_disable_interrupts();
    bool same = mpu_hw->ctrl == CTRL_ON && (mpu_hw->mair[0] & 0xffu) == MAIR_NORMAL;
    for (unsigned i = 0; same && i < CORE1_REGIONS_MAX; i++) {
        mpu_hw->rnr = i;
        uint32_t rlar = mpu_hw->rlar;
        same = i < t->n ? rlar == core1_region_rlar(t, i) && mpu_hw->rbar == core1_region_rbar(t, i)
                        : !(rlar & M33_MPU_RLAR_EN_BITS);
    }
    restore_interrupts(irqs);
    return same;
}

mpu_open_t mpu_open(void) {
    mpu_open_t was;
    was.irqs = save_and_disable_interrupts();
    was.ctrl = mpu_hw->ctrl;
    __dmb();
    mpu_hw->ctrl = 0;
    __dsb();
    __isb();
    return was;
}

void mpu_close(mpu_open_t was) {
    __dmb();
    mpu_hw->ctrl = was.ctrl;
    __dsb();
    __isb();
    restore_interrupts(was.irqs);
}
