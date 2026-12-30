// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Getting the board ready to lose power (docs/design/ext4.md §16, decision 43): the steps behind
// the `poweroff` command (shell/shell.c) and the shutdown button (core/pwrbtn.h), so both do the
// same.
//
// The log files' lines and every write held back go to the card; open files get up to
// POWEROFF_WAIT_US to end; then the card is unmounted as `sd unmount` does, and it is safe to cut
// power. Files still open then: refused, the card mounted and committed. To halt, core 1 must be
// idle too: nothing would serve a script's requests.
//
// No Pico SDK: host tested (tests/test_poweroff.c). Core 0, from the main loop.

#ifndef SOS_POWEROFF_H
#define SOS_POWEROFF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define POWEROFF_WAIT_US 10000000u
#define POWEROFF_POLL_US 100000u        // how often to ask poweroff_step() while it waits
#define POWEROFF_TEXT_MAX 256           // room for any text below

typedef enum {
    POWEROFF_WAITING,                   // for open files, or core 1: ask again
    POWEROFF_REFUSED,                   // not safe to cut power; the text says why
    POWEROFF_READY,                     // the card is unmounted: safe
    POWEROFF_READY_LOST,                // safe, but the card failed writes; the text says so
} poweroff_state_t;

// Starts one and returns its number, or 0 if one is under way already. One that nobody has stepped
// to its end POWEROFF_STALE_US past its wait (its job was stopped with Ctrl-Z) is taken over. The
// caller has asked whether it may, and with `halt` whether new firmware is on trial
// (flashop_holding()).
#define POWEROFF_STALE_US 1000000u
unsigned poweroff_begin(bool halt, uint64_t now_us);

// What to say before the power is cut, or NULL: the firmware in flash is damaged (core/updrun.h), and
// the board that still runs might not start again. Said, never a reason to refuse: the card is
// safer unmounted whatever happens to the power.
const char *poweroff_warning(void);

// What it would wait for now, in words, in `buf`; false when nothing.
bool poweroff_waits_for(char *buf, size_t len);

// The next step of number `id`; anything but POWEROFF_WAITING ends it. The first writes what is held
// back, so that a power cut during the wait loses nothing written before it. `text` is empty, or a
// sentence without a full stop at its end. A card job (a format, a scan) is refused at once, and so
// is one that was taken over.
poweroff_state_t poweroff_step(unsigned id, uint64_t now_us, char *text, size_t len);

// Gives number `id` up, unless it was taken over; it has unmounted nothing.
void poweroff_cancel(unsigned id);

#endif
