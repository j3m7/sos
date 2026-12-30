// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/route_out.h"

#include <string.h>

#include "lwip/ip4.h"
#include "lwip/netif.h"

static route_table_t fixed;                 // its `net` and `pinned` aren't used
static uint32_t pinned[2];

void route_out_use(const route_table_t *t) {
    fixed = *t;
}

unsigned route_out_number(const struct netif *n) {
    if (n->name[0] == 'w' && n->name[1] == '1')     // the driver's name for its access point
        return FW_AP;
    if (n->flags & NETIF_FLAG_ETHARP)
        return FW_WIFI;
    return n->name[0] == 'w' && n->name[1] == 'g' ? FW_WG : FW_INTERFACES;
}

static struct netif *netif_of(unsigned interface) {
    struct netif *n;
    NETIF_FOREACH(n) {
        if (route_out_number(n) == interface)
            return n;
    }
    return NULL;
}

// The bits of a netmask, up to the first 0: one with holes counts as the wider subnet.
static uint8_t bits(uint32_t mask) {
    uint8_t n = 0;
    while (n < 32 && mask >> (31 - n) & 1)
        n++;
    return n;
}

// any_link: an interface with an address is up, whatever its link.
static route_table_t table(bool any_link) {
    route_table_t t = fixed;
    memset(t.net, 0, sizeof(t.net));
    memcpy(t.pinned, pinned, sizeof(t.pinned));
    const struct netif *n;
    NETIF_FOREACH(n) {
        unsigned i = route_out_number(n);
        if (i < FW_INTERFACES)
            t.net[i] = (route_net_t){.up = any_link || (netif_is_up(n) && netif_is_link_up(n)),
                                     .address = lwip_ntohl(netif_ip4_addr(n)->addr),
                                     // The driver names the board itself as the gateway of its own
                                     // network: nothing is behind that.
                                     .gateway = i == FW_AP ? 0 : lwip_ntohl(netif_ip4_gw(n)->addr),
                                     .prefix = bits(lwip_ntohl(netif_ip4_netmask(n)->addr))};
    }
    return t;
}

route_table_t route_out_table(void) {
    return table(false);
}

route_found_t route_out_find(uint32_t to) {
    route_table_t t = table(false);
    return route_find(&t, to);
}

bool route_out_reaches(const ip_addr_t *to) {
    return route_out_find(lwip_ntohl(ip_2_ip4(to)->addr)).state == ROUTE_OK;
}

void route_out_pin(const uint32_t servers[2]) {
    memcpy(pinned, servers, sizeof(pinned));
}

unsigned route_out_default(void) {
    return route_default(&fixed);
}

struct netif *route_out_wifi(void) {
    struct netif *n = netif_of(FW_WIFI);
    return n && netif_is_up(n) && netif_is_link_up(n) && !ip4_addr_isany(netif_ip4_addr(n)) ? n
                                                                                            : NULL;
}

bool route_out_source_ok(unsigned interface, uint32_t from) {
    route_table_t t = table(true);
    return route_source_ok(&t, interface, from);
}

// --- lwIP's hooks -------------------------------------------------------------------------------

static err_t lose(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    (void)n;
    (void)p;                                // the caller's to free
    (void)to;
    return ERR_RTE;
}

static struct netif sink = {.output = lose, .mtu = 1500, .name = {'n', 'o'}};

// The interface an address of ours belongs to: route_ours(), without the table, as every packet of
// a connection asks.
static struct netif *owner(const ip4_addr_t *address) {
    struct netif *n, *found = NULL;
    NETIF_FOREACH(n) {
        if (ip4_addr_eq(address, netif_ip4_addr(n)) && netif_is_up(n) && netif_is_link_up(n) &&
            route_out_number(n) < FW_INTERFACES &&
            (!found || route_out_number(found) == FW_WIFI))     // two have it: not Wi-Fi
            found = n;
    }
    return found;
}

static uint32_t pass_from, pass_to;         // in network order

void route_out_pass(uint32_t from, uint32_t to) {
    pass_from = lwip_htonl(from);
    pass_to = lwip_htonl(to);
}

static bool passes(const ip4_addr_t *src, const ip4_addr_t *dest) {
    return pass_from && ((src->addr == pass_from && dest->addr == pass_to) ||
                         (src->addr == pass_to && dest->addr == pass_from));
}

struct netif *sos_ip4_route(const ip4_addr_t *src, const ip4_addr_t *dest) {
    struct netif *n = NULL;
    if (src && !ip4_addr_isany_val(*src) && !passes(src, dest)) {
        n = owner(src);
    } else {
        route_found_t f = route_out_find(lwip_ntohl(dest->addr));
        if (f.state == ROUTE_OK)
            n = netif_of(f.interface);
    }
    return n ? n : &sink;
}

const ip4_addr_t *sos_ip4_gateway(const struct netif *n, const ip4_addr_t *dest) {
    static ip4_addr_t gateway;              // lwIP reads it at once, under its lock
    route_table_t t = table(false);
    gateway.addr = lwip_htonl(route_gateway(&t, route_out_number(n), lwip_ntohl(dest->addr)));
    return ip4_addr_isany_val(gateway) ? NULL : &gateway;
}

bool route_out_subnet(const struct netif *n, uint32_t *address, uint8_t *prefix) {
    *address = lwip_ntohl(netif_ip4_addr(n)->addr);
    *prefix = (uint8_t)__builtin_popcount(netif_ip4_netmask(n)->addr);
    return *address != 0;
}
