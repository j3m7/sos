// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw_live.h"

#include <stddef.h>

static fw_set_t live, before;               // before: while a trial runs, what it goes back to
static bool started, trial;
static uint64_t trial_us;                   // when it began

fw_set_t fw_live_defaults(void) {
    return (fw_set_t){.open = {[FW_WIFI] = true, [FW_WG] = true},
                      .ssh_port = FW_SSH_PORT, .http_port = FW_HTTP_PORT};
}

const fw_set_t *fw_live(void) {
    if (!started) {
        live = fw_live_defaults();
        started = true;
    }
    return &live;
}

bool fw_live_lets_in(const fw_set_t *s, const fw_who_t *who) {
    if (who->console)
        return true;
    const fw_packet_t syn = {.interface = who->interface, .protocol = FW_TCP, .from = who->from,
                             .to_port = s->ssh_port, .tcp_flags = FW_TCP_SYN};
    int rule;
    return fw_judge(s, &syn, &rule) == FW_ALLOW;
}

fw_live_result_t fw_live_change(const fw_set_t *s, const fw_who_t *who, uint64_t now_us) {
    if (trial)
        return FW_LIVE_BUSY;
    before = *fw_live();
    live = *s;
    if (fw_live_lets_in(s, who))
        return FW_LIVE_DONE;
    trial = true;
    trial_us = now_us;
    return FW_LIVE_TRIAL;
}

const char *fw_live_keep(const fw_who_t *who, uint64_t now_us) {
    if (!fw_live_left(now_us))
        return "no change is on trial";
    if (!who->console && who->since_us <= trial_us)
        return "this session was there before the change: log in again and type it there";
    trial = false;
    return NULL;
}

void fw_live_forget(void) {
    live = fw_live_defaults();
    started = true;
    trial = false;
}

uint64_t fw_live_left(uint64_t now_us) {
    uint64_t gone = now_us - trial_us;
    return trial && gone < FW_TRIAL_US ? FW_TRIAL_US - gone : 0;
}

bool fw_live_poll(uint64_t now_us) {
    if (!trial || fw_live_left(now_us))
        return false;
    trial = false;
    live = before;
    return true;
}
