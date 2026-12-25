// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw_live.h"

#include <stddef.h>
#include <string.h>

static fw_set_t live, before;               // before: while a trial runs, what it goes back to
static bool trial;
static uint64_t trial_us;                   // when it began

fw_set_t fw_live_defaults(void) {
    return (fw_set_t){.open = {[FW_WIFI] = true, [FW_WG] = true},
                      .ssh_port = FW_SSH_PORT, .http_port = FW_HTTP_PORT};
}

const fw_set_t *fw_live(void) {
    return &live;
}

_Static_assert(NET_POLICIES >= FW_INTERFACES, "a policy for each");

void fw_live_put(const fw_set_t *s, settings_network_t *net) {
    const fw_set_t usual = fw_live_defaults();
    memset(net->rule, 0, sizeof(net->rule));
    memset(net->policy, 0, sizeof(net->policy));
    net->rules = s->rules;
    for (unsigned i = 0; i < s->rules; i++)
        fw_rule_save(&s->rule[i], net->rule[i]);
    net->policies = 0;
    for (unsigned i = 0; i < FW_INTERFACES; i++) {
        if (s->open[i] == usual.open[i])
            continue;
        uint8_t *p = net->policy[net->policies++];
        p[0] = (uint8_t)i;
        p[1] = s->open[i];
    }
}

bool fw_live_load(const settings_network_t *net) {
    trial = false;
    live = fw_live_defaults();
    if (net && fw_rules_load(&live, net->rule[0], net->rules * (size_t)FW_RULE_LEN)) {
        bool known = true;
        for (unsigned i = 0; i < net->policies; i++) {
            if (net->policy[i][0] < FW_INTERFACES)
                live.open[net->policy[i][0]] = net->policy[i][1] == 1;
            else
                known = false;
        }
        if (known)
            return true;
    }
    live.rules = 0;
    memset(live.open, 0, sizeof(live.open));
    return false;
}

bool fw_live_lets_in(const fw_set_t *s, const fw_who_t *who) {
    if (who->console)
        return true;
    const fw_packet_t syn = {.interface = who->interface, .protocol = FW_TCP, .from = who->from,
                             .to_port = s->ssh_port, .tcp_flags = FW_TCP_SYN};
    int rule;
    return fw_judge(s, &syn, &rule) == FW_ALLOW;
}

fw_live_result_t fw_live_change(const fw_set_t *s, const fw_who_t *who, uint64_t now_us,
                                fw_save_fn save, const char **why) {
    if (trial)
        return FW_LIVE_BUSY;
    if (fw_live_lets_in(s, who)) {
        *why = save(s);
        if (*why)
            return FW_LIVE_NOT_SAVED;
        live = *s;
        return FW_LIVE_DONE;
    }
    before = live;
    live = *s;
    trial = true;
    trial_us = now_us;
    return FW_LIVE_TRIAL;
}

const char *fw_live_keep(const fw_who_t *who, uint64_t now_us, fw_save_fn save) {
    if (!fw_live_left(now_us))
        return "no change is on trial";
    if (!who->console && who->since_us <= trial_us)
        return "this session was there before the change: log in again and type it there";
    const char *why = save(&live);
    if (!why)
        trial = false;
    return why;
}

void fw_live_forget(void) {
    live = fw_live_defaults();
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
