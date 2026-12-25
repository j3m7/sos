// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_WDOG_H
#define SOS_WDOG_H

#include <stdbool.h>
#include <stdint.h>

// Hardware watchdog. Everything runs from the main loop, so only the main loop (and long boot
// steps such as the Wi-Fi connect) feed it: if the loop stops coming round for SOS_WATCHDOG_MS,
// the chip resets. SOS_WATCHDOG_MS=0 (CMake cache) disables it.

// Record why the last reset happened, then start the watchdog. Call once, early in main().
void wdog_start(void);

// Start it again after the boot ROM turned it off (core/updrun.c).
void wdog_rearm(void);

// Reload the watchdog counter.
void wdog_feed(void);

// How long ago that was, in ms. For core 0.
uint32_t wdog_unfed_ms(void);

// True if the last reset was a watchdog timeout (not a `reboot` command or power-on).
bool wdog_caused_reset(void);

// Restart now, as `reboot` and Lua's sos.reboot() do: what the log files haven't written yet goes
// to the card first, and the board then leaves the Wi-Fi network if it is on one (0.1 s more;
// about 2 s at most, with a chip that doesn't answer). Doesn't return. The caller logs why. The
// next boot doesn't count it as a watchdog timeout (wdog_caused_reset()), so /autorun.lua runs
// after it.
void wdog_reboot(void) __attribute__((noreturn));

#if SOS_BOARD_PLUS2
// The same, into the image in the update slot at `slot_offset`, once, on trial (docs/design/ota.md
// §4). Returns only if the boot ROM refuses.
void wdog_reboot_update(uint32_t slot_offset);
#endif

// Stop for good, as `poweroff --halt` does once the card is unmounted: core 0 stays here,
// feeding the watchdog (a halt is not a hang) and blinking the LED five times a second, a
// pattern no running board shows (core/ledpat.h), until a reset or a power cycle. Nothing else
// runs again: no shell, no polls. The caller has put everything away first (the card, the
// network, core 1). Doesn't return.
void wdog_halt(void) __attribute__((noreturn));

#endif
