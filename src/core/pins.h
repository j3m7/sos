// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's GPIO pins and who uses them (#442): one place, so that `pin` (shell/pin_cmd.h)
// shows every pin's owner and refuses to change an owned one, naming it (libgpiod's "consumer"),
// and so that a setting that names a pin (the SD card-detect pin, #191) can refuse SOS's own.
//
// Two kinds of owner:
//   - reserved: SOS's fixed pins (pins_reserved, a static table): the UART console, the RTC's
//     I2C, the SD card's SPI, and the board's own (the Pico 2 W's Wi-Fi chip; the plain Pico 2's
//     regulator mode, USB sense, LED and VSYS sense, on the same pins). The numbers below are
//     the ones the drivers use (files/sdcard.c, time/rtc.c).
//   - claimed: pins a setting or a feature takes at run time (pins_claim): the card-detect pin,
//     Lua hardware access (#40).
// Pure C, no SDK: the firmware, the host tests and tools/host (mkconfig) all use it.

#ifndef SOS_PINS_H
#define SOS_PINS_H

#include <stdbool.h>

#define PINS_MAX 48             // bank 0 of the RP2350B (GP0-GP47); the RP2350A has GP0-GP29

#define PINS_UART_TX 0          // the UART console (stdio)
#define PINS_UART_RX 1
#define PINS_RTC_SDA 4          // the Adalogger's PCF8523 on I2C0
#define PINS_RTC_SCL 5
#define PINS_SD_MISO 16         // the SD card on SPI0
#define PINS_SD_CS   17
#define PINS_SD_SCK  18
#define PINS_SD_MOSI 19
#define PINS_BOARD_23 23        // the board's own (shell/pin_board.c checks them against the SDK's
#define PINS_BOARD_24 24        // board header at build time)
#define PINS_BOARD_25 25
#define PINS_BOARD_29 29

// The owner of one of SOS's fixed pins ("SD card (SPI MISO)"), or NULL: free for a setting or
// for `pin`, or out of range.
const char *pins_reserved(unsigned pin);

// Claim `pin` for `owner`, a static string naming the use ("SD card detect"), at run time.
// Claiming it again for the same owner is fine. False if the pin is out of range, reserved, or
// held by another owner (the first claim stays; the caller says so).
bool pins_claim(unsigned pin, const char *owner);

// Give a claimed pin up.
void pins_release(unsigned pin);

// Who holds `pin`: the reserved owner, else the claimed one, else NULL.
const char *pins_owner(unsigned pin);

#endif
