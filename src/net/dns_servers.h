// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Who owns lwIP's list of DNS servers (docs/design/routing.md §6): they are those of the interface
// with the default route, and nothing else writes them. Wi-Fi's own are kept beside, for the
// lookups that have to go over Wi-Fi (net/dns_wifi.h).
//
// lwIP's lock is held in all of these.

#ifndef SOS_DNS_SERVERS_H
#define SOS_DNS_SERVERS_H

#include <stdbool.h>

#include "lwip/dns.h"

// Wi-Fi's servers in place of the lease's: `net dns`, or a fixed address's gateway. NULL: the
// lease's. Those that are 0.0.0.0 aren't there.
void dns_servers_fixed(const ip4_addr_t fixed[DNS_MAX_SERVERS]);

// The servers in the tunnel, from its settings, on or off: used while it has the default route.
// NULL: none.
void dns_servers_tunnel(const ip4_addr_t servers[DNS_MAX_SERVERS]);

// The board's own Wi-Fi network runs, and there is no other: no servers, whatever the default route,
// so that a lookup fails at once. False: the usual ones again. The driver writes one of its own when
// it brings the station up: say it again after that.
void dns_servers_off(bool off);

// The routes may have changed: give lwIP the servers that go with them.
void dns_servers_use(void);

// Wi-Fi's servers, whatever the default route. Returns how many.
unsigned dns_servers_wifi(ip4_addr_t out[DNS_MAX_SERVERS]);

// void sos_dhcp_dns(const ip4_addr_t *servers, unsigned n), declared in config/lwipopts.h for lwIP's
// DHCP client (src/net/patches/lwip-dhcp-dns.patch): the servers of a lease, at every renewal too.

#endif
