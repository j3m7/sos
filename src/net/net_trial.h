// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The one trial that the filter's rules and the routes share (docs/design/firewall.md §5): a change
// that could cut off the session that makes it goes back after a minute, unless somebody gets in and
// keeps it. One at a time: with two, a new session wouldn't say which of them is good.
//
// Who has changed something puts it back; this knows whose it is, since when, and who may keep it.
// Main loop only. Plain C, host tested.

#ifndef SOS_NET_TRIAL_H
#define SOS_NET_TRIAL_H

#include <stdbool.h>
#include <stdint.h>

#define NET_TRIAL_US    (60 * 1000000ull)

// Who makes a change.
typedef struct {
    bool console;                           // the USB console, which no change cuts off
    uint32_t from;                          // else an SSH session: its address, the interface it
    uint8_t interface;                      // came in on, and when it was let in
    uint64_t since_us;
} net_who_t;

typedef enum { NET_TRIAL_NONE, NET_TRIAL_FW, NET_TRIAL_ROUTE } net_trial_t;

// Whose change is on trial. It stays so after its time until net_trial_over() has said so.
net_trial_t net_trial(void);
// False: another change is on trial.
bool net_trial_begin(net_trial_t whose, uint64_t now_us);
// How long theirs still lasts; 0: there is none, or its time is up.
uint64_t net_trial_left(net_trial_t whose, uint64_t now_us);
// May this session keep it? NULL, or why not.
const char *net_trial_may_keep(net_trial_t whose, const net_who_t *who, uint64_t now_us);
// It is kept, or dropped. Another's isn't touched.
void net_trial_end(net_trial_t whose);
// True once when their time is up: put back what was before.
bool net_trial_over(net_trial_t whose, uint64_t now_us);

#endif
