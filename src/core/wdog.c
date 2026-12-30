// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/wdog.h"

#include "boot/picoboot_constants.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "pico/stdlib.h"

#include "core/clocks.h"
#include "core/board.h"
#include "net/wifi.h"
#if SOS_HAVE_FILES
#include "core/logfile.h"
#include "fs/fs.h"
#endif

#if SOS_WATCHDOG_MS > 16777
#error "SOS_WATCHDOG_MS exceeds the RP2350 maximum of 16777 ms"
#endif

static bool timed_out;

void wdog_start(void) {
    // Must be read before watchdog_enable() rewrites scratch[4]. watchdog_reboot(0, 0, 0)
    // (the `reboot` command) clears it, so only real timeouts count.
    timed_out = watchdog_enable_caused_reboot();
    wdog_rearm();
}

void wdog_rearm(void) {
#if SOS_WATCHDOG_MS
    watchdog_enable(SOS_WATCHDOG_MS, true);   // paused while a debugger halts the core
#endif
}

static uint32_t fed_ms;

void wdog_feed(void) {
#if SOS_WATCHDOG_MS
    watchdog_update();
#endif
    fed_ms = to_ms_since_boot(get_absolute_time());
}

uint32_t wdog_unfed_ms(void) {
    return to_ms_since_boot(get_absolute_time()) - fed_ms;
}

bool wdog_caused_reset(void) {
    return timed_out;
}

#define LEAVE_MS 100                    // for the frame that tells the access point to go out

static void before_reset(void) {
    clocks_reboot();                    // asked for: no sign against the clock it runs at
#if SOS_HAVE_FILES
    logfile_flush();                    // what the log files haven't written yet: 2 s, and a little
    wdog_feed();                        // the time from here is the commit's
    // Those lines, and every write a group still holds back (docs/design/ext4.md §16): without
    // this the reset would lose up to the group's limits of what calls had been told was
    // written. A failure is the card's (read-only, or gone), which the reset is about to end.
    (void)fs_sync_for_reset();
#endif
    sleep_ms(100);
    // Last, after the card and after the console's lines had their time: once the board has
    // left, nothing more goes over the network. Fed first: the card's work above may have used
    // most of the watchdog's time, and a chip that doesn't answer takes up to 2 s more. Where the
    // restart then doesn't happen (the boot ROM refusing an update's), Wi-Fi finds the link
    // lost, or the join it was in failed, and joins again.
    wdog_feed();
    if (wifi_leave_for_restart())
        sleep_ms(LEAVE_MS);
}

#if SOS_HAVE_SLOTS
void wdog_reboot_update(uint32_t slot_offset) {
    before_reset();
    wdog_feed();
    // A delay of 0 never restarts (RP2350-E30).
    if (rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE, 10, XIP_BASE + slot_offset, 0) != 0)
        return;
    for (;;)
        tight_loop_contents();
}
#endif

void wdog_reboot(void) {
    before_reset();
    watchdog_reboot(0, 0, 0);
    for (;;)
        tight_loop_contents();          // until the watchdog resets the chip
}

#define HALT_BLINK_MS 100               // on and off: five blinks a second

void wdog_halt(void) {
    for (bool on = true;; on = !on) {
        board_led_set(on);
        for (unsigned ms = 0; ms < HALT_BLINK_MS; ms += 10) {
            wdog_feed();
            sleep_ms(10);
        }
    }
}
