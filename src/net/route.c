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

// Without an address an interface is as good as down: nothing can be sent from it.
static bool usable(const route_net_t *n) {
    return n->up && n->address;
}

static bool in_subnet(const route_net_t *n, uint32_t address) {
    return usable(n) && prefix_has(n->address, n->prefix, address);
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

// Does Wi-Fi's subnet count as connected for an address whose longest static route is s? Its
// netmask comes from whoever runs the network, so unless it is a private one it can't take
// addresses from a static route to elsewhere, or from saved routes that can't be read.
static bool wifi_counts(const route_table_t *t, int s) {
    const route_net_t *n = &t->net[FW_WIFI];
    return route_private(n->address, n->prefix) ||
           !(t->unread || (s >= 0 && t->fixed[s].target != FW_WIFI));
}

// The longest connected subnet that has it, the first interface's of two that are the same; -1:
// none. s: longest_static() for it.
static int longest_connected(const route_table_t *t, uint32_t to, int s) {
    int best = -1;
    for (unsigned i = 0; i < FW_INTERFACES; i++)
        if (in_subnet(&t->net[i], to) && (i != FW_WIFI || wifi_counts(t, s)) &&
            (best < 0 || t->net[i].prefix > t->net[best].prefix))
            best = (int)i;
    return best;
}

// --- the way out --------------------------------------------------------------------------------

// Wi-Fi has neighbours to ask for: what isn't in its subnet needs a gateway. A tunnel has one end.
static bool needs_gateway(unsigned interface) {
    return interface == FW_WIFI;
}

// By a static route: is it in use, and what is the next hop?
static void by_static(const route_table_t *t, const route_t *r, uint32_t to, route_found_t *f) {
    if (r->target == ROUTE_UNREACHABLE) {
        f->state = ROUTE_REFUSED;
        return;
    }
    f->interface = r->target;
    const route_net_t *n = &t->net[r->target];
    if (!usable(n)) {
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

static bool is_pinned(const route_table_t *t, uint32_t to) {
    return to && (to == t->pinned[0] || to == t->pinned[1]);
}

route_found_t route_find(const route_table_t *t, uint32_t to) {
    route_found_t f = {.state = ROUTE_NONE, .index = -1, .interface = FW_INTERFACES};
    if (to >> 24 == 127)
        return f;                           // the board itself, which has no such interface
    unsigned ours = route_ours(t, to);
    if (ours < FW_INTERFACES && ours != FW_WIFI)    // Wi-Fi's is what the network says: no shortcut
        return (route_found_t){.state = ROUTE_OK, .from = ROUTE_CONNECTED, .index = -1, .net = to,
                               .prefix = 32, .interface = (uint8_t)ours};
    if (is_pinned(t, to))
        return (route_found_t){.state = usable(&t->net[FW_WG]) ? ROUTE_OK : ROUTE_DOWN,
                               .from = ROUTE_CONNECTED, .index = -1, .net = to, .prefix = 32,
                               .interface = FW_WG};
    if (to == UINT32_MAX || to >> 28 == 14)     // to all, and multicast (224.0.0.0/4)
        return (route_found_t){.state = usable(&t->net[FW_WIFI]) ? ROUTE_OK : ROUTE_DOWN,
                               .from = ROUTE_CONNECTED, .index = -1,
                               .net = to == UINT32_MAX ? to : 0xe0000000,
                               .prefix = to == UINT32_MAX ? 32 : 4, .interface = FW_WIFI};
    int s = longest_static(t, to, FW_ANY_INTERFACE), c = longest_connected(t, to, s);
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
    bool near = to >> 16 == 0xa9fe;         // link-local (RFC 3927): on Wi-Fi's own link
    for (unsigned i = 0; !t->unread && i < FW_INTERFACES; i++)
        if (usable(&t->net[i]) && (t->net[i].gateway || (near && i == FW_WIFI)))
            return (route_found_t){.state = ROUTE_OK, .from = ROUTE_LEASE, .index = -1,
                                   .interface = (uint8_t)i,
                                   .gateway = near ? 0 : t->net[i].gateway};
    return f;
}

static int place(const route_table_t *t, uint32_t to, unsigned prefix) {
    for (unsigned k = 0; k < t->routes; k++)
        if (t->fixed[k].prefix == prefix && t->fixed[k].to == to)
            return (int)k;
    return -1;
}

unsigned route_default(const route_table_t *t) {
    if (t->unread)
        return FW_INTERFACES;
    int k = place(t, 0, 0), low = place(t, 0, 1), high = place(t, 0x80000000, 1);
    if (low >= 0 && high >= 0 && t->fixed[low].target == t->fixed[high].target)
        k = low;
    if (k < 0)
        return FW_WIFI;
    return t->fixed[k].target < FW_INTERFACES ? t->fixed[k].target : FW_INTERFACES;
}

uint32_t route_gateway(const route_table_t *t, unsigned interface, uint32_t to) {
    if (interface >= FW_INTERFACES || in_subnet(&t->net[interface], to))
        return 0;
    const route_net_t *n = &t->net[interface];
    int s = longest_static(t, to, interface);
    if (s >= 0 && t->fixed[s].gateway && reaches(n, t->fixed[s].gateway))
        return t->fixed[s].gateway;
    return usable(n) ? n->gateway : 0;
}

bool route_source_ok(const route_table_t *t, unsigned interface, uint32_t from) {
    if (is_pinned(t, from))
        return interface == FW_WG;
    if (interface == FW_AP && !in_subnet(&t->net[FW_AP], from))
        return false;                       // no routers are behind its clients
    int s = longest_static(t, from, FW_ANY_INTERFACE), c = longest_connected(t, from, s);
    int fixed = s >= 0 && !wide(t->fixed[s].prefix) ? t->fixed[s].prefix : -1;
    int subnet = c >= 0 && !wide(t->net[c].prefix) ? t->net[c].prefix : -1;
    // Its own subnet's hosts reach the board, also when that doesn't count for the way out.
    if (interface < FW_INTERFACES && in_subnet(&t->net[interface], from) &&
        t->net[interface].prefix > fixed && t->net[interface].prefix > subnet)
        return true;
    if (fixed >= 0 && fixed >= subnet)
        return t->fixed[s].target == interface;
    return subnet < 0 || (unsigned)c == interface;
}

bool route_keeps(const route_table_t *now, const route_table_t *then, unsigned interface, uint32_t from) {
    return route_source_ok(then, interface, from) &&
           route_gateway(then, interface, from) == route_gateway(now, interface, from);
}

unsigned route_ours(const route_table_t *t, uint32_t address) {
    for (unsigned i = FW_INTERFACES; i-- > 0;)
        if (usable(&t->net[i]) && t->net[i].address == address)
            return i;
    return FW_INTERFACES;
}

// --- the static ones ----------------------------------------------------------------------------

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

route_state_t route_fixed_state(const route_table_t *t, unsigned k) {
    const route_t *r = &t->fixed[k];
    if (r->target == ROUTE_UNREACHABLE)
        return ROUTE_REFUSED;
    const route_net_t *n = &t->net[r->target];
    if (!usable(n))
        return ROUTE_DOWN;
    bool inside = r->prefix >= n->prefix && in_subnet(n, r->to);    // no gateway is asked for
    if (r->gateway ? !reaches(n, r->gateway) : !n->gateway && needs_gateway(r->target) && !inside)
        return ROUTE_NO_GATEWAY;
    return ROUTE_OK;
}

// --- as text ------------------------------------------------------------------------------------

// Addresses a packet can be for, one by one: not this board's own 127.0.0.0/8, 0.0.0.0/8, nor
// multicast and what is above it.
static bool unicast(uint32_t address) {
    unsigned first = address >> 24;
    return first && first != 127 && first < 224;
}

const char *route_parse_to(route_t *r, const char *word) {
    memset(r, 0, sizeof(*r));
    if (!strcmp(word, "default"))
        return NULL;
    if (!prefix_parse(word, &r->to, &r->prefix))
        return "a route starts with where to, like 10.0.0.0/8, or default";
    return wide(r->prefix) || unicast(r->to) ? NULL : "no packet to there leaves the board";
}

const char *route_parse(route_t *r, const char *text) {
    char w[PREFIX_WORD];
    prefix_word(&text, w);
    const char *err = route_parse_to(r, w);
    if (err)
        return err;
    prefix_word(&text, w);
    int i = fw_interface_number(w);
    uint8_t whole;
    if (i == FW_AP)
        return "no route leads into the board's own network (ap) but that of its subnet";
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
           (r->target == FW_WIFI || r->target == FW_WG || r->target == ROUTE_UNREACHABLE) &&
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
