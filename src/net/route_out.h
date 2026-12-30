// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The routes (net/route.h) around lwIP: which interface each packet leaves through, and by which
// gateway (docs/design/routing.md §4). lwIP asks through two hooks (config/lwipopts.h), and its own
// choice, the default interface among them, is never used.
//
// The interfaces' state is read from lwIP's list at every lookup, so there is no copy to go stale.
// lwIP's lock is held in all of these; its hooks run in its interrupt.

#ifndef SOS_ROUTE_OUT_H
#define SOS_ROUTE_OUT_H

#include <stdbool.h>
#include <stdint.h>

#include "lwip/ip_addr.h"
#include "net/route.h"

struct netif;

// The static routes from now on: `fixed`, `routes` and `unread` are copied. Until the first call
// there are none.
void route_out_use(const route_table_t *t);

// The table as it is now, with the interfaces' state.
route_table_t route_out_table(void);

// The way to an address, as something without an address of its own would go (route_find()).
route_found_t route_out_find(uint32_t to);
// Is there one? Asked before a connection is opened: with no route tcp_connect() may still say
// ERR_OK, and it would wait for a timeout.
bool route_out_reaches(const ip_addr_t *to);

// The table's `pinned` from now on: 0: none.
void route_out_pin(const uint32_t servers[2]);

// Which interface has the default route (route_default()).
unsigned route_out_default(void);

// Wi-Fi, for what must not follow the table (routing.md §5): a socket is tied to it with
// udp_bind_netif() or tcp_bind_netif(). NULL: it is down or has no address.
struct netif *route_out_wifi(void);

// May a packet from this address come in here (route_source_ok())? An interface without a link
// counts as long as it has an address.
bool route_out_source_ok(unsigned interface, uint32_t from);

// An interface's own address and prefix. It has them without a link too, one that is set as well as a
// lease, and routes and filter count with them then: nothing else may use the same. False: none.
bool route_out_subnet(const struct netif *n, uint32_t *address, uint8_t *prefix);

// The filter's and the table's number for an interface of lwIP's; FW_INTERFACES: neither knows it.
unsigned route_out_number(const struct netif *n);

// The packet that is being passed on (net/fw_in.h): it, and an error lwIP sends its sender in place of the
// host it is for, leave by the route to where they go. Every other source has to be an address of the
// board's. 0, 0: none.
void route_out_pass(uint32_t from, uint32_t to);

// lwIP's hooks, declared where it is given them (config/lwipopts.h): sos_ip4_route()
// (LWIP_HOOK_IP4_ROUTE_SRC) never answers NULL, as lwIP would then choose itself. For what is to be
// lost it names a sink, an interface that isn't in lwIP's list and answers ERR_RTE to every packet.
// sos_ip4_gateway() (LWIP_HOOK_ETHARP_GET_GW) answers NULL if there is no gateway.

#endif
