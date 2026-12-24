// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The filter's rules in use, and changes on trial (docs/design/firewall.md §5): a change that would
// refuse a new SSH session like the one that makes it goes back after a minute, unless somebody
// gets in and keeps it. In RAM only.
//
// Main loop only. Plain C: the caller has the clock, the session, and hands the rules to the
// filter (net/fw_in.h).

#ifndef SOS_FW_LIVE_H
#define SOS_FW_LIVE_H

#include <stdbool.h>
#include <stdint.h>

#include "net/fw.h"

#define FW_TRIAL_US     (60 * 1000000ull)
#define FW_SSH_PORT     22u
#define FW_HTTP_PORT    80u

// Who makes a change.
typedef struct {
    bool console;                           // the USB console, which is never filtered
    uint32_t from;                          // else an SSH session: its address, the interface it
    uint8_t interface;                      // came in on, and when it was let in
    uint64_t since_us;
} fw_who_t;

typedef enum {
    FW_LIVE_DONE,                           // in use, to stay
    FW_LIVE_TRIAL,                          // in use for FW_TRIAL_US
    FW_LIVE_BUSY,                           // nothing changed: another change is on trial
} fw_live_result_t;

// Nothing set: both interfaces open, no rules.
fw_set_t fw_live_defaults(void);

// What is in use: from the start, fw_live_defaults().
const fw_set_t *fw_live(void);
fw_live_result_t fw_live_change(const fw_set_t *s, const fw_who_t *who, uint64_t now_us);
// Keep the change that is on trial. NULL, or why not.
const char *fw_live_keep(const fw_who_t *who, uint64_t now_us);
// How long the trial still lasts, or 0: there is none.
uint64_t fw_live_left(uint64_t now_us);
// The defaults from now on, whatever was in use or on trial (`config reset`).
void fw_live_forget(void);

// True once when a trial's time is up: fw_live() is again what was before.
bool fw_live_poll(uint64_t now_us);

// Would these rules let `who` open a new SSH session?
bool fw_live_lets_in(const fw_set_t *s, const fw_who_t *who);

#endif
