// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection: see core1_mpu.h.

#include "core/core1_mpu.h"

#ifdef CORE1_MPU

#include "hardware/regs/addressmap.h"
#include "hardware/structs/mpu.h"
#include "hardware/sync.h"

#include "core/core1_statics.h"

// The PSRAM (chip select 1) through the cache, and past it every other way to reach it
// (uncached, not allocating, untranslated), up to SRAM.
#define PSRAM_START (XIP_BASE + 0x01000000u)

#define MAIR_NORMAL 0xffu               // attribute 0: normal memory, write-back, as the default map

static core1_span_t span(const void *p, size_t len) {
    return (core1_span_t){(uint32_t)(uintptr_t)p, (uint32_t)((uintptr_t)p + len)};
}

static bool in_sram(core1_span_t s) {
    return s.start >= SRAM_BASE;
}

bool core1_mpu_plan(core1_regions_t *t, const void *stack, size_t stack_len, const core1_mem_t *mem) {
    *t = (core1_regions_t){0};
    if (!stack || !mem->block || !mem->arena)
        return false;
    core1_span_t sram[3] = {span(stack, stack_len), span(mem->block, mem->block_len)};
    core1_span_t psram[1];
    unsigned ns = 2, np = 0;
    core1_span_t arena = span(mem->arena, mem->arena_len);
    if (in_sram(arena))
        sram[ns++] = arena;
    else
        psram[np++] = arena;
    // Core 1's statics, and before them what privileged code on core 1 keeps: a task under this
    // plan runs with privilege, and its sleep and its tick write there.
    core1_span_t statics = span(__core1_priv_start,
                                (uintptr_t)__core1_statics_end - (uintptr_t)__core1_priv_start);
    // Vectors, code that runs from RAM, .data and .bss; then the heap and core 0's stack.
    core1_regions_add(t, (core1_span_t){SRAM_BASE, statics.start}, CORE1_MAY_RUN);
    core1_regions_except(t, (core1_span_t){statics.end, SRAM_END}, 0, sram, ns);
    core1_regions_except(t, (core1_span_t){PSRAM_START, SRAM_BASE}, 0, psram, np);
    return !t->failed;
}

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
