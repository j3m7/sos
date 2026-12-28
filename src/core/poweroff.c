// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See poweroff.h.

#include "core/poweroff.h"

#include <stdio.h>

#include "core/clocks.h"
#include "core/core1.h"
#include "core/logfile.h"
#if SOS_HAVE_FILES
#include "files/holds.h"
#include "files/sdcard.h"
#endif

static bool running, to_halt;
static uint64_t until_us;

bool poweroff_waits_for(char *buf, size_t len) {
#if SOS_HAVE_FILES
    if (sdcard_mounted() && files_busy()) {
        snprintf(buf, len, "%d holder%s of open files (a file command, an SFTP transfer, a "
                 "script or program (core1 stop), mail or a write being saved)", files_holders(),
                 files_holders() == 1 ? "" : "s");
        return true;
    }
#endif
    if (to_halt && core1_running()) {
        snprintf(buf, len, "%s running on core 1", core1_task_name() ? core1_task_name() : "a task");
        return true;
    }
    return false;
}

bool poweroff_begin(bool halt, uint64_t now_us) {
    if (running)
        return false;
#if SOS_HAVE_FILES
    logfile_flush();
    (void)sdcard_commit();              // looked at again, and reported, at the end
#endif
    to_halt = halt;
    until_us = now_us + POWEROFF_WAIT_US;
    running = true;
    return true;
}

void poweroff_cancel(void) {
    running = false;
}

poweroff_state_t poweroff_step(uint64_t now_us, char *text, size_t len) {
    text[0] = '\0';
#if SOS_HAVE_FILES
    const char *busy = sdcard_busy();   // a format or a card job: not a matter of seconds
#else
    const char *busy = NULL;
#endif
    char held[160];
    bool waits = !busy && poweroff_waits_for(held, sizeof(held));
    if (waits && now_us < until_us)
        return POWEROFF_WAITING;
    running = false;
#if SOS_HAVE_FILES
    logfile_flush();
    const char *err = sdcard_commit();
    // A card that is read-only after an error takes nothing more: what it didn't commit is lost
    // whether power stays or not, so the card is unmounted all the same, and the loss said.
    bool lost = err && sdcard_read_only();
    if (err && !lost) {
        snprintf(text, len, "the card didn't take what was written (%s); not safe to cut power "
                 "yet: see 'sd info'", err);
        return POWEROFF_REFUSED;
    }
#else
    bool lost = false;
#endif
    if (busy) {
        snprintf(text, len, "refused: %s. Nothing was unmounted: not safe to cut power until it "
                 "ends", busy);
        return POWEROFF_REFUSED;
    }
    if (waits) {
        snprintf(text, len, "refused: %s after 10 s. %s, and the card is still mounted", held,
                 lost ? "The card is read-only after an error (see 'sd info')"
                      : "What was written is on the card");
        return POWEROFF_REFUSED;
    }
#if SOS_HAVE_FILES
    if (lost)
        snprintf(text, len, "the card is read-only after an error: what it hadn't committed by "
                 "then is lost (the log says how much)");
    // Also when the card isn't mounted: the log writer's retry would mount it (and write) after
    // the caller said it was safe.
    if (!sdcard_unmount_by_hand("poweroff") && !lost) {
        snprintf(text, len, "the card failed its last writes: the last changes may be missing");
        lost = true;
    }
#endif
    clocks_reboot();                    // a power cut from here on is no sign against the clock
    return lost ? POWEROFF_READY_LOST : POWEROFF_READY;
}
