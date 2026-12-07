// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's GPIO pins and who uses them (#442): one place, so that `pin` (shell/pin_cmd.h)
// shows every pin's owner and refuses to change an owned one, naming it (libgpiod's "consumer"),
// and so that a setting that names a pin (the SD card-detect pin, #191) can refuse SOS's own.
//
// Two kinds of owner:
//   - reserved: SOS's fixed pins (pins_reserved, a static table): the UART console, the RTC's
//     I2C, the SD card's SPI, and the board's own (the Wi-Fi chip and, on the Pico 2 W, VSYS
//     sense; on the Pico Plus 2 W the Wi-Fi chip on the same pins, plus GPIO40-43, 45 and 47).
//     The numbers below are the ones the drivers use (files/sdcard.c, time/rtc.c).
//   - claimed: pins a setting or a feature takes at run time (pins_claim): the card-detect pin,
//     Lua hardware access (#40).
// Pure C, no SDK: the firmware, the host tests and tools/host (mkconfig) all use it. The board
// family comes from SOS_BOARD_PLUS2 (0 or 1, cmake/board.cmake), which every build that compiles
// pins.c must define: the host builds define 0 (docs/design/board-plus2w.md §3.2).

#ifndef SOS_PINS_H
#define SOS_PINS_H

#include <stdbool.h>

#define PINS_MAX 48             // bank 0 of the RP2350B (GP0-GP47); the RP2350A has GP0-GP29

#define PINS_UART_TX 0          // the UART console (stdio)
#define PINS_UART_RX 1
#define PINS_RTC_SDA 4          // the Adalogger's PCF8523 on I2C0 (reserved with that carrier)
#define PINS_RTC_SCL 5
#define PINS_SD_MISO 16         // the SD card on SPI0
#define PINS_SD_CS   17
#define PINS_SD_SCK  18
#define PINS_SD_MOSI 19
#define PINS_WL_REG_ON 23       // the Wi-Fi chip's (shell/pin_board.c checks them against the SDK's
#define PINS_WL_DATA   24       // board header at build time)
#define PINS_WL_CS     25
#define PINS_BOARD_29  29       // the Wi-Fi chip's clock; on the Pico 2 W also VSYS sense

#ifndef SOS_BOARD_PLUS2
#error "core/pins.h: SOS_BOARD_PLUS2 isn't defined (cmake/board.cmake; host builds define 0)"
#endif
#if !defined(SOS_CARRIER_ADALOGGER) || !defined(SOS_HAVE_FILES)
#error "core/pins.h: the carrier isn't defined (cmake/board.cmake; host builds define the Adalogger's)"
#endif

// The Pimoroni Pico Plus 2 W's own pins, off the header (its schematic; board-plus2w.md §1.3).
#define PINS_PLUS2_GP26_ADC 40  // GPIO40-42: the header's GP26-28 through 1k (resistor array
#define PINS_PLUS2_GP27_ADC 41  // RN2), for the RP2350B's ADC0-2
#define PINS_PLUS2_GP28_ADC 42
#define PINS_PLUS2_VSYS     43  // VSYS sense (ADC3)
#define PINS_PLUS2_BUTTON   45  // the user switch, also BOOTSEL
#define PINS_PLUS2_PSRAM_CS 47  // the PSRAM's chip select (QMI CS1)

// The VSYS sense pin: GP29 on the Pico 2 family (shared with the Wi-Fi clock on the Pico 2 W),
// GPIO43 on the Pico Plus 2 W.
#if SOS_BOARD_PLUS2
#define PINS_BOARD_VSYS PINS_PLUS2_VSYS
#else
#define PINS_BOARD_VSYS PINS_BOARD_29
#endif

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
