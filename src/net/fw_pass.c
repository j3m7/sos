// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw_pass.h"

#include <stddef.h>

// The two ends as a flow has them.
static fw_flow_t ends(const fw_packet_t *p) {
    bool echo = p->protocol == FW_ICMP;
    return (fw_flow_t){.from = p->from, .to = p->to, .from_port = echo ? p->icmp_id : p->from_port,
                       .to_port = echo ? 0 : p->to_port, .protocol = p->protocol, .interface = p->interface};
}

static void expire(fw_flows_t *f, uint32_t now_ms) {
    for (unsigned i = 0; i < FW_FLOWS; i++)
        if (f->flow[i].protocol && now_ms - f->flow[i].at_ms >= FW_FLOW_MS)
            f->flow[i].protocol = 0;
}

static fw_flow_t *same_way(fw_flows_t *f, const fw_flow_t *k) {
    for (unsigned i = 0; i < FW_FLOWS; i++) {
        fw_flow_t *w = &f->flow[i];
        if (w->protocol == k->protocol && w->interface == k->interface && w->from == k->from && w->to == k->to &&
            w->from_port == k->from_port && w->to_port == k->to_port)
            return w;
    }
    return NULL;
}

// The one that this answers.
static fw_flow_t *other_way(fw_flows_t *f, const fw_flow_t *k) {
    bool echo = k->protocol == FW_ICMP;     // its id is the same both ways
    fw_flow_t back = {.from = k->to, .to = k->from, .from_port = echo ? k->from_port : k->to_port,
                      .to_port = echo ? 0 : k->from_port, .protocol = k->protocol,
                      .interface = k->interface == FW_AP ? FW_WIFI : FW_AP};
    return same_way(f, &back);
}

static void remember(fw_flows_t *f, const fw_flow_t *k, uint32_t now_ms) {
    fw_flow_t *w = same_way(f, k);
    if (!w) {
        fw_flow_t *free = NULL, *oldest = NULL, *own = NULL;
        unsigned of_it = 0;
        for (unsigned i = 0; i < FW_FLOWS; i++) {
            fw_flow_t *x = &f->flow[i];
            if (!x->protocol) {
                free = x;
                continue;
            }
            if (!oldest || now_ms - x->at_ms > now_ms - oldest->at_ms)
                oldest = x;
            if (x->from != k->from || x->interface != k->interface)
                continue;
            of_it++;
            if (!own || now_ms - x->at_ms > now_ms - own->at_ms)
                own = x;
        }
        w = of_it >= FW_FLOWS_EACH ? own : free ? free : oldest;
        *w = *k;
    }
    w->at_ms = now_ms;
}

// An error passes to the host that sent what it is about, if that did pass through.
static bool error_ok(fw_flows_t *f, const fw_packet_t *p) {
    if ((p->icmp_type != FW_UNREACHABLE && p->icmp_type != FW_TIME_EXCEEDED) || !p->quoted_protocol ||
        p->quoted_from != p->to)
        return false;
    if (p->quoted_protocol == FW_TCP)
        return true;                        // no table: as for its segments
    bool echo = p->quoted_protocol == FW_ICMP;
    const fw_flow_t about = {.from = p->quoted_from, .to = p->quoted_to,
                             .from_port = echo ? p->quoted_id : p->quoted_from_port,
                             .to_port = echo ? 0 : p->quoted_to_port, .protocol = p->quoted_protocol,
                             .interface = p->interface == FW_AP ? FW_WIFI : FW_AP};
    if (echo)
        return (p->quotes_echo ? same_way(f, &about) : other_way(f, &about)) != NULL;
    return same_way(f, &about) || other_way(f, &about);
}

// Without a look at the rules: it answers something, or never passes.
typedef enum { ANSWERS, NEVER, BEGINS } kind_t;

static kind_t kind(fw_flows_t *f, const fw_packet_t *p, uint32_t now_ms) {
    fw_flow_t k = ends(p), *w;
    switch (p->protocol) {
    case FW_TCP:
        if ((p->tcp_flags & (FW_TCP_SYN | FW_TCP_ACK)) == FW_TCP_SYN)
            return BEGINS;
        return p->tcp_flags & (FW_TCP_ACK | FW_TCP_RST) ? ANSWERS : NEVER;
    case FW_UDP:
        w = other_way(f, &k);
        if (w)
            w->at_ms = now_ms;
        return w ? ANSWERS : BEGINS;
    case FW_ICMP:
        if (p->icmp_type == FW_ECHO)
            return BEGINS;
        if (p->icmp_type == FW_ECHO_REPLY)
            return other_way(f, &k) ? ANSWERS : NEVER;
        return error_ok(f, p) ? ANSWERS : NEVER;
    default:
        return NEVER;
    }
}

fw_action_t fw_pass(const fw_set_t *s, fw_flows_t *f, fw_limit_t *l, const fw_packet_t *p, uint32_t now_ms,
                    int *rule) {
    *rule = FW_NOT_JUDGED;
    if (!p->ttl)
        return FW_SILENT;                   // lwIP would count on from 255
    expire(f, now_ms);
    kind_t k = kind(f, p, now_ms);
    if (k == NEVER)
        return FW_SILENT;
    if (k == BEGINS) {
        fw_verdict_t v = fw_judge(s, p, rule);
        if (v == FW_DROP)
            return FW_SILENT;
        if (v == FW_REJECT) {
            fw_action_t no = p->protocol == FW_TCP ? fw_refusal(p) : FW_PROHIBITED;
            return no == FW_SILENT || fw_limit_refusal(l, now_ms) ? no : FW_LIMITED;
        }
    }
    if (p->ttl == 1)                        // it ends here: lwIP says so, but to ICMP
        return p->protocol == FW_ICMP || fw_limit_refusal(l, now_ms) ? FW_TAKE : FW_LIMITED;
    if (k == BEGINS && p->protocol != FW_TCP) {
        const fw_flow_t w = ends(p);
        remember(f, &w, now_ms);
    }
    return FW_TAKE;
}
