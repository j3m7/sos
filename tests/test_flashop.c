// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/flashop.c: which stores an image on trial may write (docs/design/ota.md §6).

#include "test.h"

#include "core/core1.h"
#include "core/flashop.h"
#include "core/log.h"
#include "hardware/flash.h"
#include "pico/flash.h"
#include "pico/stdlib.h"

static unsigned ran;
static int result;
int flash_safe_execute(void (*fn)(void *), void *param, uint32_t timeout_ms) {
    (void)timeout_ms;
    if (result == PICO_OK)
        fn(param);
    return result;
}
uint64_t time_us_64(void) { return 0; }
bool core1_collect_fault(void) { return false; }
void log_msg(int pri, const char *fmt, ...) { (void)pri; (void)fmt; }
void __real_flash_range_program(uint32_t at, const uint8_t *data, size_t count);
void __real_flash_range_program(uint32_t at, const uint8_t *data, size_t count) {
    (void)at; (void)data; (void)count;
}
static void work(void *param) { (void)param; ran++; }

static bool writes(flashop_store_t store) {
    unsigned was = ran;
    bool ok = flashop_run(store, work, NULL);
    CHECK_EQ(ran, was + ok);                    // refused: nothing ran
    return ok;
}

static const struct {
    flashop_store_t store;
    bool on_trial;
} stores[] = {
    {FLASHOP_CONFIG, false}, {FLASHOP_FEATURES, false}, {FLASHOP_HOSTKEY, false},
    {FLASHOP_ROOT, false}, {FLASHOP_FAILCOUNT, true}, {FLASHOP_HISTORY, true},
    {FLASHOP_UPDATE, true},
};

TEST(the_hold) {
    for (int round = 0; round < 2; round++) {
        CHECK(!flashop_holding());
        for (unsigned i = 0; i < sizeof(stores) / sizeof(stores[0]); i++)
            CHECK(writes(stores[i].store));
        flashop_hold(true);
        CHECK(flashop_holding());
        for (unsigned i = 0; i < sizeof(stores) / sizeof(stores[0]); i++)
            CHECK_EQ(writes(stores[i].store), stores[i].on_trial);
        flashop_hold(false);
    }
    result = -1;                                // core 1 didn't stop
    CHECK(!writes(FLASHOP_CONFIG));
}

TEST_MAIN(RUN(the_hold);)
