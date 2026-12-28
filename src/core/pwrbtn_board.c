// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shutdown button's hardware and its shutdown (pwrbtn.h).

#include "core/pwrbtn.h"

#if SOS_BOARD_PLUS2

#include "core/flashop.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/pins.h"
#include "core/wdog.h"
#include "hardware/gpio.h"
#include "net/wifi.h"
#include "pico/time.h"

_Static_assert(PIMORONI_PICO_PLUS2_W_USER_SW_PIN == PINS_PLUS2_BUTTON, "core/pins.h: the button's pin");

static pwrbtn_t button;

void pwrbtn_init(void) {
    gpio_init(PINS_PLUS2_BUTTON);       // an input; the board pulls it up, the button pulls it down
    gpio_disable_pulls(PINS_PLUS2_BUTTON);
}

bool pwrbtn_led(bool *on) {
    return pwrbtn_shows(&button, on);
}

void pwrbtn_poll(void) {
    switch (pwrbtn_step(&button, !gpio_get(PINS_PLUS2_BUTTON), flashop_holding(), time_us_64())) {
    case PWRBTN_SLEEP:
        break;
    case PWRBTN_AGAIN:
        loop_due_now();
        break;
    case PWRBTN_HALT:
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "halted: safe to cut power");
        log_flush();
        wifi_stop();
        sleep_ms(100);                  // the lines above reach the console, as reboot's do
        wdog_halt();
    }
}

#endif
