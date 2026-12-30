// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Name lookups that go over Wi-Fi, to Wi-Fi's DNS servers, whatever the routes say
// (docs/design/routing.md §6): the time servers' and the tunnel's peer's, without which no tunnel
// starts. lwIP's resolver asks where the default route leads, which may be into the tunnel.
//
// One lookup at a time, others wait for it. Nothing is kept between lookups. Callers use
// net_resolve_wifi() (net/resolve.h).

#ifndef SOS_DNS_WIFI_H
#define SOS_DNS_WIFI_H

#include "lwip/dns.h"

#define DNS_WIFI_TRIES  3u

// As dns_gethostbyname(), but never ERR_OK: ERR_INPROGRESS, and `found` is called once, from lwIP's
// context. ERR_MEM: too many wait, the one whose `found` is running among them. ERR_RTE: Wi-Fi is down
// or has no servers. ERR_ARG: not a name. The caller holds lwIP's lock.
err_t dns_wifi_ask(const char *name, dns_found_callback found, void *arg);

#endif
