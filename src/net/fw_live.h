// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The filter's rules in use, and changes on trial (docs/design/firewall.md §5): a change that would
// refuse a new SSH session like the one that makes it goes back after a minute, unless somebody
// gets in and keeps it. A change is saved when it is there to stay, never while it is on trial.
//
// Main loop only. Plain C: the caller has the clock, the session, the flash, and hands the rules to
// the filter (net/fw_in.h).

#ifndef SOS_FW_LIVE_H
#define SOS_FW_LIVE_H

#include <stdbool.h>
#include <stdint.h>

#include "net/fw.h"
#include "net/net_settings.h"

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
    FW_LIVE_NOT_SAVED,                      // nothing changed: saving it failed
} fw_live_result_t;

// Saves a set of rules: NULL, or why not, having then saved nothing.
typedef const char *(*fw_save_fn)(const fw_set_t *s);

// Nothing set: both interfaces open, no rules.
fw_set_t fw_live_defaults(void);

// To and from the settings record (net/net_settings.h). A policy is in it if it isn't the default.
void fw_live_put(const fw_set_t *s, settings_network_t *net);
// At boot: use what is saved. NULL: it can't be read. False, and every interface is closed without a
// rule, for that and for rules that don't load.
bool fw_live_load(const settings_network_t *net);

// What is in use. Before fw_live_load(): every interface closed.
const fw_set_t *fw_live(void);
// Saved first, then in use; on trial it is in use only. *why (NOT_SAVED): save()'s reason.
fw_live_result_t fw_live_change(const fw_set_t *s, const fw_who_t *who, uint64_t now_us,
                                fw_save_fn save, const char **why);
// Save and keep the change that is on trial. NULL, or why not: the trial goes on then.
const char *fw_live_keep(const fw_who_t *who, uint64_t now_us, fw_save_fn save);
// How long the trial still lasts, or 0: there is none.
uint64_t fw_live_left(uint64_t now_us);
// The defaults from now on, whatever was in use or on trial (`config reset`).
void fw_live_forget(void);

// True once when a trial's time is up: fw_live() is again what was before.
bool fw_live_poll(uint64_t now_us);

// Would these rules let `who` open a new SSH session?
bool fw_live_lets_in(const fw_set_t *s, const fw_who_t *who);

#endif
