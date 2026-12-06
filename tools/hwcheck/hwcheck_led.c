// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: the park image's LED, which says what the board is doing at a glance. The Pico Plus
// 2 W's LED is on the RM2's own GPIO 0 (CYW43_WL_GPIO_LED_PIN), so only the cyw43 driver can
// drive it: the park image starts the driver once at boot and keeps it up (hw_wifi_checks()
// then uses it as it is), and a worker on the driver's async context sets the LED every 125 ms.
//
//   slow blink (1 Hz)   idle, waiting for a request
//   fast blink (4 Hz)   a pass is running
//   on                  the last request had a FAIL (until the next request)
//
// No LED change, and no other cyw43 work, runs while the flash is out of XIP mode: every flash
// command, erase and program (and the PSRAM setup, which reads the PSRAM's ID through the same
// QMI) runs inside hw_flash_quiet_begin()/end(), which hold the async context's lock. With the
// threadsafe_background context (pico_cyw43_arch_none) the driver's interrupt only marks work
// pending while the lock is held; the work, the LED's included, runs when it is given back.
//
// The RAM-only image has none of this: there the hooks do nothing and the LED stays off.

#include "hwcheck.h"

#if HWCHECK_PARK

#include "pico/async_context.h"
#include "pico/cyw43_arch.h"

#define TICK_MS 125u

static int init_result = 1;             // cyw43_arch_init()'s, or 1 before hw_led_start()
static volatile hw_led_mode_t mode = HW_LED_IDLE;
static uint tick;
static bool on;
static async_at_time_worker_t worker;

static void step(async_context_t *ctx, async_at_time_worker_t *w) {
    tick++;
    bool want;
    switch (mode) {
    case HW_LED_PASS: want = tick & 1; break;               // 125 ms on, 125 ms off: 4 Hz
    case HW_LED_FAILED: want = true; break;
    default: want = (tick / 4) & 1; break;                  // 500 ms on, 500 ms off: 1 Hz
    }
    if (want != on) {
        cyw43_gpio_set(&cyw43_state, CYW43_WL_GPIO_LED_PIN, want);
        on = want;
    }
    async_context_add_at_time_worker_in_ms(ctx, w, TICK_MS);
}

int hw_led_start(void) {
    init_result = cyw43_arch_init();
    if (init_result == 0) {
        worker.do_work = step;
        async_context_add_at_time_worker_in_ms(cyw43_arch_async_context(), &worker, TICK_MS);
    }
    return init_result;
}

int hw_led_wifi_up(void) {
    return init_result;
}

void hw_led_mode(hw_led_mode_t m) {
    mode = m;
}

void hw_flash_quiet_begin(void) {
    if (init_result == 0)
        async_context_acquire_lock_blocking(cyw43_arch_async_context());
}

void hw_flash_quiet_end(void) {
    if (init_result == 0)
        async_context_release_lock(cyw43_arch_async_context());
}

#else
typedef int hwcheck_led_ram_only;       // the RAM-only image has no LED (not an empty file)
#endif
