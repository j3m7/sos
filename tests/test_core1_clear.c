// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1_clear.c against a cache as the RP2350's datasheet has it (§4.4.1): `through` is what the core sees at 0x11...,
// `chip` the PSRAM itself, at 0x15.... A dirty line can go out at any moment; here each does at the end, the worst one. (Whether
// the chip's own cache is so, only a board shows: `core1 clear`.)

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "core/core1_clear.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"
#include "test.h"

#define BYTES (64 * 1024u)
#define LINES (BYTES / 8)
static uint8_t *const through = (uint8_t *)(uintptr_t)0x11000000u, *const chip = (uint8_t *)(uintptr_t)0x15000000u;
static enum { INVALID, CLEAN, DIRTY } line[LINES];
static unsigned barriers, drops, late;
static size_t range_at, range_n;

// After the first drop somebody reads some of the range: old data, in lines that are clean.
void barrier(void) {
    if (barriers++)
        return;
    for (size_t i = range_at / 8; i < (range_at + range_n) / 8; i += 5) {
        line[i] = CLEAN;
        memcpy(through + i * 8, chip + i * 8, 8);
    }
}

void xip_cache_invalidate_range(uintptr_t start, uintptr_t n) {
    size_t from = start - 0x01000000u;
    CHECK(from % 8 == 0 && n % 8 == 0 && from + n <= BYTES);
    for (size_t i = from / 8; i < (from + n) / 8; i++) {
        late += (memcmp(chip + i * 8, "\0\0\0\0\0\0\0", 8) != 0) != !drops;     // the first before all zeros, the second after them
        line[i] = INVALID;
    }
    CHECK(barriers == 2 * drops);       // one between the first and the zeros, one between them and the second
    drops++;
}

// The last user's: every third line written and not in the chip yet, every third read, the others not in the cache.
static void used(void) {
    memset(chip, 0x11, BYTES);
    for (size_t i = 0; i < LINES; i++) {
        line[i] = i % 3 == 0 ? DIRTY : i % 3 == 1 ? CLEAN : INVALID;
        memset(through + i * 8, line[i] == DIRTY ? 0x22 : line[i] == CLEAN ? 0x11 : 0x77, 8);   // 0x77: no line, no read
    }
    barriers = drops = late = 0;
}

// All dirty lines go out; then what a core reads at 0x11...
static void evict(void) {
    for (size_t i = 0; i < LINES; i++) {
        if (line[i] == DIRTY)
            memcpy(chip + i * 8, through + i * 8, 8);
        if (line[i] == INVALID)
            memcpy(through + i * 8, chip + i * 8, 8);
    }
}

static bool all(const uint8_t *p, size_t n, uint8_t v) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != v)
            return false;
    return true;
}

TEST(psram) {
    for (size_t from = 0; from <= 96; from += 32)
        for (size_t n = 0; n <= 32768; n = n ? n * 2 : 32) {
            used();
            range_at = from;
            range_n = n;
            core1_clear(through + from, n);
            CHECK(!late && drops == 2 && barriers == 2);
            evict();
            CHECK(all(through + from, n, 0) && all(chip + from, n, 0));
            for (size_t i = 0; i < LINES; i++)      // beside it nothing is lost: the dirty ones went out
                if (i * 8 < from || i * 8 >= from + n)
                    CHECK(all(chip + i * 8, 8, i % 3 == 0 ? 0x22 : 0x11) && all(through + i * 8, 8, i % 3 == 0 ? 0x22 : 0x11));
        }
}

// Not whole lines, or in SRAM: through the cache, as before.
TEST(others) {
    used();
    memset(line, 0, sizeof line);
    memset(through, 0x22, BYTES);
    core1_clear(through + 4, 60);
    CHECK(!barriers && all(through + 4, 60, 0) && through[3] == 0x22 && through[64] == 0x22 && all(chip, BYTES, 0x11));
    static _Alignas(32) uint8_t sram[96];
    memset(sram, 0x33, sizeof sram);
    core1_clear(sram + 32, 32);
    CHECK(!barriers && all(sram, 32, 0x33) && all(sram + 32, 32, 0) && all(sram + 64, 32, 0x33));
}

static void map(uint8_t *at) {
    if (mmap(at, BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != at) {
        perror("the PSRAM's addresses");
        exit(1);
    }
}

TEST_MAIN(
    map(through);
    map(chip);
    RUN(psram);
    RUN(others);
)
