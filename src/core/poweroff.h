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

// Starts one, writing what is held back first of all, so that a power cut during the wait loses
// nothing written before it. False if one is under way already. The caller has asked whether it
// may, and with `halt` whether new firmware is on trial (flashop_holding()).
bool poweroff_begin(bool halt, uint64_t now_us);

// What it would wait for now, in words, in `buf`; false when nothing.
bool poweroff_waits_for(char *buf, size_t len);

// The next step of the one under way; anything but POWEROFF_WAITING ends it. `text` is empty, or
// a sentence without a full stop at its end. A card job (a format, a scan) is refused at once.
poweroff_state_t poweroff_step(uint64_t now_us, char *text, size_t len);

// Gives up the one under way; nothing was unmounted.
void poweroff_cancel(void);

#endif
