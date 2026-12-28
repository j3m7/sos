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
#include "core/poweroff.h"
#include "core/wdog.h"
#include "hardware/gpio.h"
#include "net/wifi.h"
#include "pico/time.h"

_Static_assert(PIMORONI_PICO_PLUS2_W_USER_SW_PIN == PINS_PLUS2_BUTTON, "core/pins.h: the button's pin");

static enum { IDLE, STARTING, STOPPING, DARK } state;
static pwrbtn_hold_t hold;
static uint32_t dark_ms;

void pwrbtn_init(void) {
    gpio_init(PINS_PLUS2_BUTTON);       // an input; the board pulls it up, the button pulls it down
    gpio_disable_pulls(PINS_PLUS2_BUTTON);
}

bool pwrbtn_led(bool *on) {
    *on = state != DARK;
    return state != IDLE;
}

static void refused(const char *why) {
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shutdown button: %s", why);
    state = DARK;
    dark_ms = to_ms_since_boot(get_absolute_time());
}

void pwrbtn_poll(void) {
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool held = pwrbtn_hold(&hold, !gpio_get(PINS_PLUS2_BUTTON), now_ms);
    char text[POWEROFF_TEXT_MAX];
    switch (state) {
    case IDLE:
        // The main loop's longest sleep is well under PWRBTN_GAP_MS: no wake of its own needed.
        if (held) {
            state = STARTING;           // the LED first: this pass ends with it on
            loop_due_now();
        }
        break;
    case STARTING:
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "poweroff --halt (from the shutdown button)");
        if (flashop_holding())          // the trial's end would never come
            refused("refused: " FLASHOP_HELD_TEXT);
        else if (!poweroff_begin(true, time_us_64()))
            refused("refused: a 'poweroff' is waiting for open files");
        else
            state = STOPPING;
        break;
    case STOPPING:
        switch (poweroff_step(time_us_64(), text, sizeof(text))) {
        case POWEROFF_WAITING:
            loop_due(time_us_64() + POWEROFF_POLL_US);
            break;
        case POWEROFF_REFUSED:
            refused(text);
            break;
        case POWEROFF_READY_LOST:
            log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shutdown button: %s", text);
            // fall through
        case POWEROFF_READY:
            log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "halted: safe to cut power");
            log_flush();
            wifi_stop();
            sleep_ms(100);              // the lines above reach the console, as reboot's do
            wdog_halt();
        }
        break;
    case DARK:
        if (now_ms - dark_ms >= PWRBTN_DARK_MS)
            state = IDLE;
        break;
    }
}

#endif
