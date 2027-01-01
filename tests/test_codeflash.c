// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/codeflash.c: which flash the window for programs' code shows, and that nothing outside the area is ever written.

#include <string.h>

#include "core/codeflash.h"
#include "core/flashlayout.h"
#include "core/flashop.h"
#include "hardware/flash.h"
#include "hardware/structs/qmi.h"
#include "hardware/xip_cache.h"
#include "test.h"

#define START 0x9f0000u
#define END   0xff0000u

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
fake_qmi_t fake_qmi;
static uintptr_t dropped_from, dropped;
static unsigned drops, erases, programs;
static bool refuses;

void xip_cache_invalidate_range(uintptr_t from, uintptr_t n) {
    dropped_from = from;
    dropped = n;
    drops++;
}
void flash_range_erase(uint32_t at, size_t n) {
    CHECK(n == 4096 && at >= START && at + n <= END);
    memset(fake_flash + at, 0xff, n);
    erases++;
}
void flash_range_program(uint32_t at, const uint8_t *from, size_t n) {
    CHECK(at >= START && at + n <= END);
    memcpy(fake_flash + at, from, n);
    programs++;
}
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *of) {
    CHECK_EQ(store, FLASHOP_CODE);
    if (!refuses)
        fn(of);
    return !refuses;
}

// Where in flash an address ends up, as the data sheet has it (12.14.4): 4 translations of 4 MB from 0x10000000 on, each with a base
// and a size in steps of 4 KB. 0: a bus error.
static uint32_t shown(uint32_t address) {
    uint32_t a = fake_qmi.atrans[(address - 0x10000000u) >> 22], in = address & 0x3fffffu;
    return in < (a >> 16 & 0x7ffu) * 4096 ? (a & 0xfffu) * 4096 + in : 0;
}

TEST(what_the_window_shows) {
    fake_qmi.atrans[0] = 123, fake_qmi.atrans[1] = 456;
    CHECK_EQ(codeflash_map(), 0);
    CHECK(fake_qmi.atrans[0] == 123 && fake_qmi.atrans[1] == 456);
    for (uint32_t at = 0; at < CODEAREA_BYTES; at += 4096)
        CHECK_EQ(shown(CODEFLASH_WINDOW + at), START + at);
    CHECK_EQ(shown(CODEFLASH_WINDOW + CODEAREA_BYTES - 1), END - 1);
    CHECK_EQ(shown(CODEFLASH_WINDOW + CODEAREA_BYTES), 0);
    CHECK(drops == 1 && dropped_from == CODEFLASH_WINDOW - 0x10000000u && dropped == CODEAREA_BYTES);
    CHECK(codeflash_map() == 0 && drops == 1);
    for (unsigned i = 2; i < 4; i++) {
        uint32_t right = fake_qmi.atrans[i];
        fake_qmi.atrans[i] = 0;
        CHECK_EQ(codeflash_map(), i - 1);
        CHECK(fake_qmi.atrans[i] == right && drops == i);
    }
    CHECK(codeflash_map() == 2 && drops == 3);
}

TEST(what_is_written) {
    static uint8_t page[256] = { 1, 2, 3 }, got[256];
    const codearea_flash_t *f = &codeflash_chip;
    CHECK(f->erase(f->ctx, 0) && f->erase(f->ctx, CODEAREA_BYTES - 4096) && erases == 2);
    CHECK(f->program(f->ctx, 0, page, 256) && f->program(f->ctx, CODEAREA_BYTES - 256, page, 256) && programs == 2);
    f->read(f->ctx, CODEAREA_BYTES - 256, got, 256);
    CHECK_MEM(got, page, 256);
    CHECK(!memcmp(fake_flash + START, page, 256) && !memcmp(fake_flash + END - 256, page, 256));
    static const struct { uint32_t at, n; } bad[] = {
        { CODEAREA_BYTES, 256 }, { CODEAREA_BYTES - 256, 512 }, { 0u - 256, 256 }, { 0u - 256, 512 }, { 1, 256 }, { 0, 255 }, { 0, 0 }, { 0, 0u - 256 },
    };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++)
        CHECK(!f->program(f->ctx, bad[i].at, page, bad[i].n));
    CHECK(!f->erase(f->ctx, CODEAREA_BYTES) && !f->erase(f->ctx, 256) && !f->erase(f->ctx, 0u - 4096));
    CHECK(erases == 2 && programs == 2);
    refuses = true;
    CHECK(!f->erase(f->ctx, 0) && !f->program(f->ctx, 0, page, 256));
}

TEST_MAIN(RUN(what_the_window_shows); RUN(what_is_written);)
