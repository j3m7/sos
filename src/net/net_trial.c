// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/net_trial.h"

#include <stddef.h>

static net_trial_t on;
static uint64_t began_us;

net_trial_t net_trial(void) {
    return on;
}

bool net_trial_begin(net_trial_t whose, uint64_t now_us) {
    if (on)
        return false;
    on = whose;
    began_us = now_us;
    return true;
}

uint64_t net_trial_left(net_trial_t whose, uint64_t now_us) {
    uint64_t gone = now_us - began_us;
    return on == whose && gone < NET_TRIAL_US ? NET_TRIAL_US - gone : 0;
}

const char *net_trial_may_keep(net_trial_t whose, const net_who_t *who, uint64_t now_us) {
    if (on && on != whose)
        return on == NET_TRIAL_FW ? "the change on trial is one of the filter's: 'fw keep'"
                                  : "the change on trial is a route: 'route keep'";
    if (!net_trial_left(whose, now_us))
        return "no change is on trial";
    if (!who->console && who->since_us <= began_us)
        return "this session was there before the change: log in again and type it there";
    return NULL;
}

void net_trial_end(net_trial_t whose) {
    if (on == whose)
        on = NET_TRIAL_NONE;
}

bool net_trial_over(net_trial_t whose, uint64_t now_us) {
    if (on != whose || net_trial_left(whose, now_us))
        return false;
    on = NET_TRIAL_NONE;
    return true;
}
