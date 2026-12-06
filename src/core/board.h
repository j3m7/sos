// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The Wi-Fi chip's state and the board's LED, which hangs off the chip on both boards SOS runs on
// (cmake/board.cmake). The sensor reads that differ between them are in sensors_board.c.

#ifndef SOS_BOARD_H
#define SOS_BOARD_H

#include <stdbool.h>

// Whether the Wi-Fi chip's driver started (cyw43_arch_init). It does at nearly every boot; when
// it doesn't, SOS boots on without the network (#546): the driver's lock has no context then,
// and everything that would take it (the LED and VSYS on the Pico 2 W, lwIP, the `wifi`, `net`
// and TLS paths) checks this first. False until main() sets it.
bool board_radio_ok(void);
void board_radio_set(bool ok);

// The board's LED: the Wi-Fi chip's GPIO, so off while the chip's driver isn't running.
void board_led_set(bool on);

#endif
