// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/route.h"

#include <stdio.h>
#include <string.h>

#include "net/prefix.h"

// --- subnets ------------------------------------------------------------------------------------

bool route_private(uint32_t net, unsigned prefix) {
    static const struct {
        uint32_t net;
        uint8_t prefix;
    } spaces[] = {{0x0a000000, 8}, {0xac100000, 12}, {0xc0a80000, 16},      // RFC 1918
                  {0x64400000, 10}, {0xa9fe0000, 16}};                      // 6598, 3927
    for (unsigned i = 0; i < sizeof(spaces) / sizeof(spaces[0]); i++)
        if (prefix >= spaces[i].prefix && prefix_has(spaces[i].net, spaces[i].prefix, net))
            return true;
    return false;
}

// Prefixes that stand for the whole internet: some providers write two of /1 for the default.
static bool wide(unsigned prefix) {
    return prefix <= 1;
}

static bool in_subnet(const route_net_t *n, uint32_t address) {
    return n->up && prefix_has(n->address, n->prefix, address);
}

// Does the interface's subnet count as connected? Its netmask comes from whoever runs the network,
// so it can't take the internet from a static route that has it, or that may have (`unread`).
static bool connected(const route_table_t *t, unsigned i) {
    const route_net_t *n = &t->net[i];
    if (!n->up || !n->address)
        return false;
    if (route_private(n->address, n->prefix))
        return true;
    if (t->unread)
        return false;
    for (unsigned k = 0; k < t->routes; k++)
        if (wide(t->fixed[k].prefix))
            return false;
    return true;
}

// --- the way out --------------------------------------------------------------------------------

// Wi-Fi has neighbours to ask for: what isn't in its subnet needs a gateway. A tunnel has one end.
static bool needs_gateway(unsigned interface) {
    return interface == FW_WIFI;
}

// Is a gateway one of this interface's now?
static bool reaches(const route_net_t *n, uint32_t gateway) {
    return in_subnet(n, gateway) && gateway != n->address;
}

// The longest static route that has the address, of those to `target` (FW_ANY_INTERFACE: all).
static int longest_static(const route_table_t *t, uint32_t to, unsigned target) {
    int best = -1;
    for (unsigned k = 0; k < t->routes; k++) {
        const route_t *r = &t->fixed[k];
        if (prefix_has(r->to, r->prefix, to) && (target == FW_ANY_INTERFACE || r->target == target) &&
            (best < 0 || r->prefix > t->fixed[best].prefix))
            best = (int)k;
    }
    return best;
}

// The longest connected subnet that has it, the first interface's of two that are the same; -1:
// none.
static int longest_connected(const route_table_t *t, uint32_t to) {
    int best = -1;
    for (unsigned i = 0; i < FW_INTERFACES; i++)
        if (connected(t, i) && in_subnet(&t->net[i], to) &&
            (best < 0 || t->net[i].prefix > t->net[best].prefix))
            best = (int)i;
    return best;
}

// By a static route: is it in use, and what is the next hop?
static void by_static(const route_table_t *t, const route_t *r, uint32_t to, route_found_t *f) {
    if (r->target == ROUTE_UNREACHABLE) {
        f->state = ROUTE_REFUSED;
        return;
    }
    f->interface = r->target;
    const route_net_t *n = &t->net[r->target];
    if (!n->up) {
        f->state = ROUTE_DOWN;
        return;
    }
    uint32_t gateway = r->gateway ? r->gateway : n->gateway;
    if (r->gateway ? !reaches(n, gateway)
                   : !gateway && needs_gateway(r->target) && !in_subnet(n, to)) {
        f->state = ROUTE_NO_GATEWAY;
        return;
    }
    f->state = ROUTE_OK;
    // lwIP asks for no gateway in the interface's own subnet.
    f->gateway = in_subnet(n, to) ? 0 : gateway;
}

route_found_t route_find(const route_table_t *t, uint32_t to) {
    route_found_t f = {.state = ROUTE_NONE, .index = -1, .interface = FW_INTERFACES};
    int s = longest_static(t, to, FW_ANY_INTERFACE), c = longest_connected(t, to);
    if (s >= 0 && (c < 0 || t->fixed[s].prefix >= t->net[c].prefix)) {
        f.from = ROUTE_STATIC;
        f.index = s;
        f.net = t->fixed[s].to;
        f.prefix = t->fixed[s].prefix;
        by_static(t, &t->fixed[s], to, &f);
        return f;
    }
    if (c >= 0) {
        const route_net_t *n = &t->net[c];
        return (route_found_t){.state = ROUTE_OK, .from = ROUTE_CONNECTED, .index = -1,
                               .net = n->address & prefix_mask(n->prefix), .prefix = n->prefix,
                               .interface = (uint8_t)c};
    }
    for (unsigned i = 0; !t->unread && i < FW_INTERFACES; i++)
        if (t->net[i].up && t->net[i].gateway)
            return (route_found_t){.state = ROUTE_OK, .from = ROUTE_LEASE, .index = -1,
                                   .interface = (uint8_t)i, .gateway = t->net[i].gateway};
    return f;
}

uint32_t route_gateway(const route_table_t *t, unsigned interface, uint32_t to) {
    if (interface >= FW_INTERFACES || in_subnet(&t->net[interface], to))
        return 0;
    const route_net_t *n = &t->net[interface];
    int s = longest_static(t, to, interface);
    if (s >= 0 && t->fixed[s].gateway && reaches(n, t->fixed[s].gateway))
        return t->fixed[s].gateway;
    return n->up ? n->gateway : 0;
}

bool route_source_ok(const route_table_t *t, unsigned interface, uint32_t from) {
    int s = longest_static(t, from, FW_ANY_INTERFACE), c = longest_connected(t, from);
    if (s >= 0 && !wide(t->fixed[s].prefix) && (c < 0 || t->fixed[s].prefix >= t->net[c].prefix))
        return t->fixed[s].target == interface;
    return c < 0 || wide(t->net[c].prefix) || (unsigned)c == interface;
}

unsigned route_ours(const route_table_t *t, uint32_t address) {
    unsigned i = 0;
    while (i < FW_INTERFACES && !(address && t->net[i].up && t->net[i].address == address))
        i++;
    return i;
}

// --- the static ones ----------------------------------------------------------------------------

static int place(const route_table_t *t, uint32_t to, unsigned prefix) {
    for (unsigned k = 0; k < t->routes; k++)
        if (t->fixed[k].prefix == prefix && t->fixed[k].to == to)
            return (int)k;
    return -1;
}

bool route_put(route_table_t *t, const route_t *r) {
    int k = place(t, r->to, r->prefix);
    if (k < 0) {
        if (t->routes == ROUTE_MAX)
            return false;
        k = t->routes++;
    }
    t->fixed[k] = *r;
    return true;
}

bool route_take(route_table_t *t, uint32_t to, unsigned prefix) {
    int k = place(t, to, prefix);
    if (k < 0)
        return false;
    t->routes--;
    memmove(&t->fixed[k], &t->fixed[k + 1], (size_t)(t->routes - k) * sizeof(route_t));
    return true;
}

// --- as text ------------------------------------------------------------------------------------

// Addresses a packet can be for, one by one: not this board's own 127.0.0.0/8, 0.0.0.0/8, nor
// multicast and what is above it.
static bool unicast(uint32_t address) {
    unsigned first = address >> 24;
    return first && first != 127 && first < 224;
}

const char *route_parse(route_t *r, const char *text) {
    char w[PREFIX_WORD];
    memset(r, 0, sizeof(*r));
    prefix_word(&text, w);
    if (strcmp(w, "default")) {
        if (!prefix_parse(w, &r->to, &r->prefix))
            return "a route starts with where to, like 10.0.0.0/8, or default";
        if (!wide(r->prefix) && !unicast(r->to))
            return "no packet to there leaves the board";
    }
    prefix_word(&text, w);
    int i = fw_interface_number(w);
    uint8_t whole;
    if (i >= 0) {
        r->target = (uint8_t)i;
    } else if (!strcmp(w, "unreachable")) {
        r->target = ROUTE_UNREACHABLE;
    } else {
        if (strchr(w, '/') || !prefix_parse(w, &r->gateway, &whole) || !unicast(r->gateway))
            return "then comes wifi, wg, a gateway's address, or unreachable";
        r->target = FW_WIFI;
    }
    return prefix_word(&text, w) ? "a route is: WHERE wifi|wg|GATEWAY|unreachable" : NULL;
}

void route_text(const route_t *r, char out[ROUTE_TEXT]) {
    char to[PREFIX_TEXT] = "default", gateway[PREFIX_TEXT];
    const char *target = fw_interface_name(r->target);
    if (r->prefix)
        prefix_text(r->to, r->prefix, to);
    if (r->gateway) {
        prefix_text(r->gateway, 32, gateway);
        target = gateway;
    }
    snprintf(out, ROUTE_TEXT, "%s %s", to, target ? target : "unreachable");
}

// --- as saved -----------------------------------------------------------------------------------

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// to (as in a packet), prefix, target, gateway.
void route_save(const route_t *r, uint8_t out[ROUTE_LEN]) {
    put32(out, r->to);
    out[4] = r->prefix;
    out[5] = r->target;
    put32(out + 6, r->gateway);
}

static bool load(route_t *r, const uint8_t *in) {
    *r = (route_t){.to = get32(in), .prefix = in[4], .target = in[5], .gateway = get32(in + 6)};
    return r->prefix <= 32 && !(r->to & ~prefix_mask(r->prefix)) &&
           (r->target < FW_INTERFACES || r->target == ROUTE_UNREACHABLE) &&
           (!r->gateway || r->target == FW_WIFI);
}

bool route_load(route_table_t *t, const uint8_t *in, size_t len) {
    t->routes = 0;
    t->unread = false;
    bool ok = len <= ROUTE_MAX * ROUTE_LEN && !(len % ROUTE_LEN);
    for (size_t at = 0; ok && at < len; at += ROUTE_LEN) {
        route_t r;
        ok = load(&r, in + at) && place(t, r.to, r.prefix) < 0 && route_put(t, &r);
    }
    if (!ok) {
        t->routes = 0;
        t->unread = true;
    }
    return ok;
}
