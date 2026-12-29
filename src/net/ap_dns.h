// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DNS server's socket on the board's own Wi-Fi network (net/dnsd.h has what it says), and the same names
// for the board's own lookups. They are those of the DHCP server (net/ap_dhcp.h), which opens first.
// lwIP's lock is held for every call.

#ifndef SOS_AP_DNS_H
#define SOS_AP_DNS_H

#include <stdbool.h>

struct netif;

// asks: what it doesn't know it asks the joined network's servers (net/dns_relay.h). False: no socket.
bool ap_dns_open(struct netif *n, bool asks);
void ap_dns_close(void);                    // before n is removed

#endif
