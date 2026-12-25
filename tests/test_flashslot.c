// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/flashslot.c: a sector rewritten, and what is refused, over a flash in memory.

#include <string.h>

#include "core/flashlayout.h"
#include "core/flashslot.h"
#include "test.h"

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
uint8_t fake_slot[PICO_FLASH_SIZE_BYTES], fake_slot_nocache[PICO_FLASH_SIZE_BYTES];
static unsigned erases, programs;
void flash_range_erase(uint32_t offset, size_t len) {
    CHECK(offset % FLASH_SECTOR_SIZE == 0 && len == FLASH_SECTOR_SIZE);
    CHECK(offset + len <= sizeof(fake_flash));
    memset(fake_flash + offset, 0xff, len);
    erases++;
}
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len) {
    CHECK(len && offset % FLASH_PAGE_SIZE == 0 && len % FLASH_PAGE_SIZE == 0);
    CHECK(offset + len <= sizeof(fake_flash));
    for (size_t i = 0; i < len; i++)
        fake_flash[offset + i] &= data[i];              // programming only clears bits
    programs++;
}
static bool refused;
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param) {
    CHECK_EQ(store, FLASHOP_CONFIG);
    if (!refused)
        fn(param);
    return !refused;
}

TEST(source_in_flash) {
    static uint8_t ram[FLASH_PAGE_SIZE];
    const uint32_t to = FLASHLAYOUT_LOWEST_OFFSET;
    uint8_t *const windows[] = {fake_flash, fake_slot, fake_slot_nocache};
    for (unsigned i = 0; i < 3; i++) {
        erases = programs = 0;
        CHECK(!flashslot_write(FLASHOP_CONFIG, to, windows[i], FLASH_PAGE_SIZE));
        CHECK(!flashslot_write(FLASHOP_CONFIG, to, windows[i] + sizeof(fake_flash) - FLASH_PAGE_SIZE,
                               FLASH_PAGE_SIZE));
        CHECK(flashlayout_in_flash((uintptr_t)windows[i] + sizeof(fake_flash) - 1));
        CHECK(!erases && !programs);
        CHECK(flashslot_write(FLASHOP_CONFIG, to, windows[i], 16));     // less than a page: copied to RAM first
        CHECK(erases == 1 && programs == 1);
    }
    CHECK(!flashlayout_in_flash((uintptr_t)ram));
    CHECK(flashslot_write(FLASHOP_CONFIG, to, ram, sizeof(ram)));
}

TEST(sector_writes) {
    static uint8_t data[FLASH_SECTOR_SIZE + 1];
    static const size_t lens[] = {0, 1, 255, 256, 257, 4095, 4096};
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + 1);
    for (unsigned k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        memset(fake_flash, 0, sizeof(fake_flash));
        erases = programs = 0;
        CHECK(flashslot_write(FLASHOP_CONFIG, FLASH_SECTOR_SIZE, lens[k] ? data : NULL, lens[k]));
        CHECK_EQ(erases, 1);
        CHECK_MEM(fake_flash + FLASH_SECTOR_SIZE, data, lens[k]);
        for (size_t i = lens[k]; i < FLASH_SECTOR_SIZE; i++)
            if (fake_flash[FLASH_SECTOR_SIZE + i] != 0xff)
                CHECK(!"the rest isn't erased");
        CHECK_EQ(fake_flash[FLASH_SECTOR_SIZE - 1] | fake_flash[2 * FLASH_SECTOR_SIZE], 0);
    }
    erases = 0;
    CHECK(!flashslot_write(FLASHOP_CONFIG, 0, data, sizeof(data)));
    CHECK(!flashslot_write(FLASHOP_CONFIG, 0, fake_flash + FLASH_SECTOR_SIZE, 256));    // a page read from flash
    CHECK_EQ(erases, 0);
    refused = true;                                     // the write couldn't be done
    CHECK(!flashslot_write(FLASHOP_CONFIG, 0, data, 16));
    refused = false;
}

TEST_MAIN(RUN(source_in_flash); RUN(sector_writes);)
