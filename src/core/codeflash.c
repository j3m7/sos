// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/codeflash.h"

#include <stdio.h>
#include <string.h>

#include "hardware/flash.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"

#include "core/flashlayout.h"
#include "core/flashop.h"

// The end is fixed: 24 KB below the lowest store stay free, for new ones. The size is CODEAREA_BYTES, and nothing else.
#define END   0xff0000u
#define START (END - CODEAREA_BYTES)
#define STEP  4096u                     // a translation's, for where it begins and how long it is
#define PART  (4u << 20)                // what one translation shows at most
_Static_assert(END + 24 * 1024 <= FLASHLAYOUT_LOWEST_OFFSET, "the area ends below the stores");
_Static_assert(START % CODEAREA_UNIT == 0, "a unit is a way of the cache");
_Static_assert(CODEAREA_BYTES > PART && CODEAREA_BYTES <= 2 * PART, "translations 2 and 3, both used");
_Static_assert(CODEFLASH_WINDOW == XIP_BASE + 2 * PART, "where translation 2 begins");
_Static_assert(CODEAREA_SECTOR == FLASH_SECTOR_SIZE && CODEAREA_PAGE == FLASH_PAGE_SIZE, "the chip's");

static uint32_t translation(uint32_t from, uint32_t bytes) {
    return from / STEP << QMI_ATRANS2_BASE_LSB | bytes / STEP << QMI_ATRANS2_SIZE_LSB;
}

uint32_t codeflash_map(void) {
    static bool set;
    static uint32_t lost;
    const uint32_t first = translation(START, PART), second = translation(START + PART, CODEAREA_BYTES - PART);
    if (set && qmi_hw->atrans[2] == first && qmi_hw->atrans[3] == second)
        return lost;
    qmi_hw->atrans[2] = first;
    qmi_hw->atrans[3] = second;
    __dsb();
    // By address: PSRAM's lines in the same cache may have been written and not stored yet.
    xip_cache_invalidate_range(CODEFLASH_WINDOW - XIP_BASE, CODEAREA_BYTES);
    if (set && ++lost)
        printf("flash: the window for programs' code was lost, and is set again\n");
    set = true;
    return lost;
}

typedef struct {
    uint32_t at, n;
    const uint8_t *from;
} job_t;

static void do_erase(void *of) {
    const job_t *j = of;
    flash_range_erase(START + j->at, CODEAREA_SECTOR);
}

static void do_program(void *of) {
    const job_t *j = of;
    flash_range_program(START + j->at, j->from, j->n);
}

// codearea.c asks the same: once more here, where the image and the stores are one wrong number away.
static bool inside(uint32_t at, uint32_t n, uint32_t step) {
    return at < CODEAREA_BYTES && n && n <= CODEAREA_BYTES - at && at % step == 0 && n % step == 0;
}

static bool chip_erase(void *ctx, uint32_t at) {
    (void)ctx;
    job_t j = { .at = at };
    return inside(at, CODEAREA_SECTOR, CODEAREA_SECTOR) && flashop_run(FLASHOP_CODE, do_erase, &j);
}

static bool chip_program(void *ctx, uint32_t at, const uint8_t *from, uint32_t n) {
    (void)ctx;
    job_t j = { .at = at, .n = n, .from = from };
    return inside(at, n, CODEAREA_PAGE) && flashop_run(FLASHOP_CODE, do_program, &j);
}

static void chip_read(void *ctx, uint32_t at, uint8_t *to, uint32_t n) {
    (void)ctx;
    memcpy(to, flashlayout_ptr(START + at), n);
}

const codearea_flash_t codeflash_chip = { chip_erase, chip_program, chip_read, NULL };
