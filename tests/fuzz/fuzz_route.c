// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/route.c: routes as text and as saved, and a lookup in a table made of both, against a
// slow one that says it in other words. The first byte picks.

#include "fuzz.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "net/prefix.h"
#include "net/route.h"

static void need(bool ok) {
    if (!ok)
        abort();
}

// `few`: one of a few addresses close to each other, so that they meet.
static bool few;

static uint32_t take32(const uint8_t **data, size_t *size) {
    static const uint32_t near[] = {0x0a400000, 0x0a630000, 0xc0a80100, 0xcb007100,
                                    0xac100000, 0x01010100, 0x64400000, 0xe0000000};
    uint32_t v = 0;
    if (few) {
        v = fuzz_byte(data, size);
        return near[v >> 5] | (v & 3) | (v >> 2 & 7) << 6;
    }
    for (int i = 0; i < 4; i++)
        v = v << 8 | fuzz_byte(data, size);
    return v;
}

static void text(const uint8_t *data, size_t size) {
    char *s = malloc(size + 1);
    need(s);
    memcpy(s, data, size);
    s[size] = '\0';
    route_t r, again;
    if (!route_parse(&r, s)) {
        char shown[ROUTE_TEXT];
        uint8_t b[ROUTE_LEN];
        route_table_t t = {0};
        route_text(&r, shown);
        need(!route_parse(&again, shown) && !memcmp(&r, &again, sizeof(r)));
        route_save(&r, b);
        need(route_load(&t, b, sizeof(b)) && !memcmp(&r, &t.fixed[0], sizeof(r)));
    }
    free(s);
}

// Bit by bit, from the longest prefix down: whose is the first that has it?
typedef struct {
    int bits, fixed, net;                   // fixed, net: -1 unless it is that one's
} first_t;

static bool has(const route_net_t *n, uint32_t a) {
    return n->up && n->address && prefix_has(n->address, n->prefix, a);
}

static first_t first(const route_table_t *t, uint32_t to) {
    int s = -1;                             // the longest static one, for what Wi-Fi may claim
    for (int bits = 0; bits <= 32; bits++)
        for (int k = 0; k < t->routes; k++)
            if (t->fixed[k].prefix == bits && prefix_has(t->fixed[k].to, t->fixed[k].prefix, to))
                s = k;
    bool guard = t->unread || (s >= 0 && t->fixed[s].target != FW_WIFI);
    for (int bits = 32; bits >= 0; bits--) {
        if (s >= 0 && t->fixed[s].prefix == bits)
            return (first_t){bits, s, -1};
        for (int i = 0; i < FW_INTERFACES; i++)
            if (t->net[i].prefix == bits && has(&t->net[i], to) &&
                !(i == FW_WIFI && guard && !route_private(t->net[i].address, t->net[i].prefix)))
                return (first_t){bits, -1, i};
    }
    return (first_t){-1, -1, -1};
}

// The promise, in its own words: what root sends elsewhere never leaves by Wi-Fi, unless a private
// subnet there that is longer than root's route has it.
static void promise(const route_table_t *t, uint32_t to) {
    static const struct {
        uint8_t first, from, to, prefix;    // the first two bytes, and the space's own prefix
    } spaces[] = {{10, 0, 255, 8}, {172, 16, 31, 12}, {192, 168, 168, 16}, {100, 64, 127, 10},
                  {169, 254, 254, 16}};
    if (to >= 0xe0000000 && (to < 0xf0000000 || to == 0xffffffff))
        return;
    int best = -1, target = FW_WIFI;
    for (unsigned k = 0; k < t->routes; k++) {
        const route_t *r = &t->fixed[k];
        if ((r->prefix == 0 || (r->to ^ to) >> (32 - r->prefix) == 0) && r->prefix > best) {
            best = r->prefix;
            target = r->target;
        }
    }
    if (t->unread)
        target = ROUTE_UNREACHABLE;
    const route_net_t *w = &t->net[FW_WIFI];
    unsigned second = w->address >> 16 & 255;
    bool inside = false;
    for (unsigned i = 0; i < 5; i++)
        inside |= w->address >> 24 == spaces[i].first && second >= spaces[i].from &&
                  second <= spaces[i].to && w->prefix >= spaces[i].prefix;
    route_found_t f = route_find(t, to);
    bool there = w->up && w->address && (!w->prefix || (w->address ^ to) >> (32 - w->prefix) == 0);
    if (target != FW_WIFI && !(inside && there && w->prefix > best))
        need(!(f.state == ROUTE_OK && f.interface == FW_WIFI));
}

static void check(const route_table_t *t, uint32_t to) {
    route_found_t f = route_find(t, to);
    first_t is = first(t, to);
    promise(t, to);
    if (to >> 24 == 127) {
        need(f.state == ROUTE_NONE);
    } else if (t->net[FW_AP].up && to && t->net[FW_AP].address == to) {
        need(route_ours(t, to) == FW_AP);
        need(f.state == ROUTE_OK && f.interface == FW_AP && !f.gateway);
    } else if (t->net[FW_WG].up && to && t->net[FW_WG].address == to) {
        need(route_ours(t, to) == FW_WG);
        need(f.state == ROUTE_OK && f.interface == FW_WG && !f.gateway);
    } else if (to == UINT32_MAX || (to >= 0xe0000000 && to < 0xf0000000)) {
        need(f.interface == FW_WIFI && !f.gateway && (f.state == ROUTE_OK || f.state == ROUTE_DOWN));
    } else if (is.fixed >= 0) {
        const route_t *r = &t->fixed[is.fixed];
        need(f.from == ROUTE_STATIC && f.index == is.fixed && f.state != ROUTE_NONE);
        need((f.state == ROUTE_REFUSED) == (r->target == ROUTE_UNREACHABLE));
        if (f.state == ROUTE_OK) {
            const route_net_t *n = &t->net[r->target];
            need(f.interface == r->target && n->up && n->address);
            need(!has(n, to) || !f.gateway);
            need(f.gateway ? f.gateway == (r->gateway ? r->gateway : n->gateway)
                           : has(n, to) || r->target != FW_WIFI);
        }
    } else if (is.net >= 0) {
        need(f.state == ROUTE_OK && f.from == ROUTE_CONNECTED && f.interface == is.net && !f.gateway);
    } else {
        need(f.state == ROUTE_NONE || (f.state == ROUTE_OK && f.from == ROUTE_LEASE));
        if (f.state == ROUTE_OK)
            need(!t->unread && t->net[f.interface].up &&
                 (to >> 16 == 0xa9fe ? !f.gateway
                                     : f.gateway && f.gateway == t->net[f.interface].gateway));
    }

    // Coming in: its way back is here, or nowhere in particular, or it is a neighbour here.
    for (int i = 0; i < FW_INTERFACES; i++) {
        bool want = is.bits <= 1 || (has(&t->net[i], to) && t->net[i].prefix > is.bits) ||
                    (is.fixed >= 0 ? t->fixed[is.fixed].target : is.net) == i;
        want = want && (i != FW_AP || has(&t->net[i], to));     // no routers there
        need(route_source_ok(t, (unsigned)i, to) == want);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t how = fuzz_byte(&data, &size);
    if (how & 1) {
        text(data, size);
        return 0;
    }
    route_table_t t = {0};
    few = how >> 7;
    for (unsigned i = 0; i < FW_INTERFACES; i++)
        t.net[i] = (route_net_t){.up = how >> (1 + i) & 1, .address = take32(&data, &size),
                                 .gateway = i != FW_AP && how >> (4 + i) & 1
                                                ? take32(&data, &size) : 0,
                                 .prefix = fuzz_byte(&data, &size) % 33};
    uint32_t to = take32(&data, &size);
    if (few) {
        while (size) {
            route_t r = {.prefix = fuzz_byte(&data, &size) % 33};
            uint8_t target = fuzz_byte(&data, &size) & 3;
            r.to = take32(&data, &size) & prefix_mask(r.prefix);
            r.target = target == 3 ? ROUTE_UNREACHABLE : target & 1;
            r.gateway = target == 2 ? take32(&data, &size) : 0;
            if (!route_put(&t, &r))
                break;
        }
    } else if (route_load(&t, data, size)) {
        for (unsigned i = 0; i < t.routes; i++) {
            uint8_t b[ROUTE_LEN];
            route_save(&t.fixed[i], b);
            need(!memcmp(b, data + i * ROUTE_LEN, ROUTE_LEN));
        }
    } else {
        need(t.unread && !t.routes);
    }
    check(&t, to);
    for (unsigned i = 0; i < t.routes; i++)
        check(&t, t.fixed[i].to | (to & ~prefix_mask(t.fixed[i].prefix)));
    for (unsigned i = 0; i < FW_INTERFACES; i++) {
        check(&t, t.net[i].address);
        check(&t, t.net[i].address ^ 1);
        check(&t, t.net[i].address ^ 128);
        uint32_t gateway = route_gateway(&t, i, to);
        need(!gateway || t.net[i].up);
    }
    return 0;
}
