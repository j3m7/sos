// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/flashop.h"

#include "hardware/flash.h"
#include "pico/flash.h"
#include "pico/stdlib.h"

#include "core/core1.h"
#include "core/log.h"

// How long to wait for the other core to stop before giving up.
#define LOCKOUT_TIMEOUT_MS 1000

typedef struct {
    void (*fn)(void *);
    void *param;
    uint32_t us;
} timed_t;

static flashop_stats_t stats;
static bool holding;
#ifdef SOS_TEST_COMMANDS
static flashop_probe_t probe;
static void (*pre_hook)(void);
#endif

// Set when a flash_range_program() call is refused (its source isn't in RAM: flashop.h).
static volatile bool bad_source;

// -Wl,--wrap=flash_range_program (CMakeLists.txt): every program call in the image comes here.
// It runs inside flashop_run()'s callback but OUTSIDE flash_range_program's own critical
// section: before the real function turns XIP off (and the callback resumes after it is back
// on), so this wrapper may live in flash. Keep the check here: moved into the real function's
// critical section it would itself have to run from RAM. It can't log (interrupts are off), so
// it only records the refusal for flashop_run().
void __real_flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count);
void __wrap_flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count);
void __wrap_flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count) {
    if (!flashop_source_in_ram((uintptr_t)data, count, SRAM_BASE, SRAM_END)) {
        bad_source = true;
        return;
    }
    __real_flash_range_program(flash_offs, data, count);
}

// Runs with interrupts off and the other core stopped: the time measured is exactly that time.
// The timer is read from its registers and keeps counting meanwhile.
static void timed(void *arg) {
    timed_t *t = arg;
    uint64_t t0 = time_us_64();
    t->fn(t->param);
    t->us = (uint32_t)(time_us_64() - t0);
}

void flashop_hold(bool on) { holding = on; }
bool flashop_holding(void) { return holding; }

bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param) {
    if (holding && flashop_store_held(store))
        return false;                   // the caller says so, if someone asked for the write
    timed_t t = { fn, param, 0 };
    bad_source = false;
#ifdef SOS_TEST_COMMANDS
    if (pre_hook)
        pre_hook();
#endif
    // A core 1 that waits in the fault handler can't be paused: core 0 resets it first. If it faults
    // while this waits for it, the wait runs out, and is made once more after the reset.
    core1_collect_fault();
    int r = flash_safe_execute(timed, &t, LOCKOUT_TIMEOUT_MS);
    if (r != PICO_OK && core1_collect_fault())
        r = flash_safe_execute(timed, &t, LOCKOUT_TIMEOUT_MS);
    if (r != PICO_OK)
        return false;
    if (bad_source) {
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
                "flash: refused to program from a buffer outside RAM (a bug: it would lock the "
                "chip up); nothing was written");
        return false;
    }
    stats.count++;
    stats.last_us = t.us;
    if (t.us > stats.max_us)
        stats.max_us = t.us;
#ifdef SOS_TEST_COMMANDS
    probe.ops++;
    probe.sum_us += t.us;
    if (t.us > probe.max_us)
        probe.max_us = t.us;
#endif
    return true;
}

flashop_stats_t flashop_stats(void) { return stats; }

#ifdef SOS_TEST_COMMANDS
void flashop_probe_reset(void) { probe = (flashop_probe_t){0}; }
flashop_probe_t flashop_probe(void) { return probe; }
void flashop_set_pre_hook(void (*fn)(void)) { pre_hook = fn; }
#endif
