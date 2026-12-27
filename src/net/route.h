// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Routes (docs/design/routing.md): which interface a packet leaves through, by which gateway, and
// what is lost instead. The caller has the interfaces and hands their state in.
//
// Allocates nothing, blocks on nothing and keeps nothing of its own: it is read in lwIP's
// interrupt, and the table is replaced as a whole.
//
// No Pico SDK or lwIP dependency, host tested and fuzzed. Addresses are numbers: 10.0.0.1 is
// 0x0a000001.

#ifndef SOS_ROUTE_H
#define SOS_ROUTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/fw.h"

#define ROUTE_MAX           8u              // static ones
#define ROUTE_LEN           10u             // one as saved
#define ROUTE_TEXT          48u             // the longest as text, and its end
#define ROUTE_UNREACHABLE   255u            // a target: what goes there is refused

typedef struct {
    uint32_t to;                            // the bits past the prefix are 0
    uint32_t gateway;                       // 0: none, or the interface's own
    uint8_t prefix;                         // 0: the default route
    uint8_t target;                         // fw_interface_t, or ROUTE_UNREACHABLE
} route_t;

// An interface as it is now. All zeros: down. Without an address it counts as down.
typedef struct {
    bool up;                                // it has a link, or is a tunnel that is on
    uint32_t address, gateway;              // gateway 0: it has none
    uint8_t prefix;                         // of its subnet, 0 to 32
} route_net_t;

typedef struct {
    route_t fixed[ROUTE_MAX];               // static: root's
    uint8_t routes;
    bool unread;                            // the saved ones can't be read: no default route
    route_net_t net[FW_INTERFACES];
    // The tunnel's DNS servers while it has the default route, 0: none. They are the tunnel's
    // whatever Wi-Fi's subnet is: a network that claims their addresses doesn't get the lookups.
    uint32_t pinned[2];
} route_table_t;

// --- the way out --------------------------------------------------------------------------------

typedef enum {
    ROUTE_OK,
    ROUTE_NONE,                             // no route has the address
    ROUTE_REFUSED,                          // an `unreachable` one has
    ROUTE_DOWN,                             // its interface is down or gone
    ROUTE_NO_GATEWAY,                       // its gateway isn't in the interface's subnet now, or
                                            // it needs one and there is none
} route_state_t;

typedef enum { ROUTE_CONNECTED, ROUTE_LEASE, ROUTE_STATIC } route_from_t;

typedef struct {
    route_state_t state;
    route_from_t from;                      // unless ROUTE_NONE, the route that has the address:
    int index;                              // its place in fixed[], -1: not a static one
    uint32_t net;
    uint8_t prefix;
    uint8_t interface;                      // FW_INTERFACES for ROUTE_NONE and ROUTE_REFUSED
    uint32_t gateway;                       // ROUTE_OK: the next hop, 0: the address itself
} route_found_t;

// The way to an address, for what has no address of its own yet. Only ROUTE_OK goes out; the rest
// is lost, never sent another way. Whatever the routes, a tunnel's own address is
// the tunnel's, and broadcast (255.255.255.255) and multicast are Wi-Fi's.
// 127.0.0.0/8 has no route.
route_found_t route_find(const route_table_t *t, uint32_t to);

// Which interface has the rest of the internet, up or down: by a static default route, or the two of
// /1 that some write in its place. FW_WIFI if there is none, as its lease has one; FW_INTERFACES:
// it goes nowhere.
unsigned route_default(const route_table_t *t);

// The next hop for something that leaves through this interface whatever the table says, as an
// answer does; 0: the address itself, or there is no gateway.
uint32_t route_gateway(const route_table_t *t, unsigned interface, uint32_t to);

// May a packet from this address come in here? Not if its way back is another interface's own
// subnet or a static route elsewhere, except for the hosts of this one's own subnet if that is the
// longest. The default route doesn't count, nor do prefixes of /1. On the board's own network
// (FW_AP) only its subnet's hosts may.
bool route_source_ok(const route_table_t *t, unsigned interface, uint32_t from);

// Would somebody at `from`, who came in on this interface, still get in and be answered by the same
// way with the table `then` in place of `now`?
bool route_keeps(const route_table_t *now, const route_table_t *then, unsigned interface, uint32_t from);

// Which interface has this address of ours; FW_INTERFACES: none. If two have it, not Wi-Fi: its
// address comes from the network, and a tunnel's packets must not go there.
unsigned route_ours(const route_table_t *t, uint32_t address);

// Is a subnet inside private, shared or link-local space? Only such a subnet of Wi-Fi's can take
// addresses from a static route to elsewhere (routing.md §3).
bool route_private(uint32_t net, unsigned prefix);

// --- the static ones ----------------------------------------------------------------------------

// Put one in, in place of the one to the same prefix. False: no room.
bool route_put(route_table_t *t, const route_t *r);
// Take out the one to this prefix. False: there is none.
bool route_take(route_table_t *t, uint32_t to, unsigned prefix);
// Can static route k be used now, for addresses outside its interface's own subnet?
route_state_t route_fixed_state(const route_table_t *t, unsigned k);

// "10.0.0.0/8 wg", "172.16.0.0/12 192.168.1.2" (a gateway on Wi-Fi), "default wifi",
// "10.1.0.0/16 unreachable". NULL, or what is wrong.
const char *route_parse(route_t *r, const char *text);
// Only where to: "10.0.0.0/8", "default". NULL, or what is wrong.
const char *route_parse_to(route_t *r, const char *word);
void route_text(const route_t *r, char out[ROUTE_TEXT]);

void route_save(const route_t *r, uint8_t out[ROUTE_LEN]);
// len bytes of routes into t. False if one isn't a route this firmware knows: then t has none, and
// no default either (`unread`).
bool route_load(route_table_t *t, const uint8_t *in, size_t len);

#endif
