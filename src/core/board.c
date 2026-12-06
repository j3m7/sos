// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// See board.h.

#include "core/board.h"

#include "pico/cyw43_arch.h"

static bool radio_ok;

bool board_radio_ok(void) {
    return radio_ok;
}

void board_radio_set(bool ok) {
    radio_ok = ok;
}

void board_led_set(bool on) {
    if (radio_ok)                       // the LED is the Wi-Fi chip's: none without it
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
}
