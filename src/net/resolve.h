// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Name lookups through lwIP's resolver, counted (#616, net/dns_stats.h). Every SOS lookup goes
// through net_resolve(): TLS and plain connections, ping, Lua's sos.net.resolve and NTS
// queries (lwIP's SNTP client resolves on its own and isn't counted).

#ifndef SOS_NET_RESOLVE_H
#define SOS_NET_RESOLVE_H

#include "lwip/dns.h"

// As dns_gethostbyname(), with the same callback contract (found(name, addr or NULL, arg),
// called once for an ERR_INPROGRESS lookup), counted. The caller holds the lwIP lock.
err_t net_resolve(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg);

// The same over Wi-Fi, whatever the routes: for the time servers and the tunnel's peer
// (net/dns_wifi.h). Nothing is cached, so only an address answers with ERR_OK.
err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg);

// For a lookup either of them returned anything but ERR_OK or ERR_INPROGRESS for: why, for
// people ("DNS lookup refused: the resolver's table is full (4 lookups in flight)").
const char *net_resolve_refused(void);

#endif
