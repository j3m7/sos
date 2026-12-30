// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DHCP server's socket on the board's own Wi-Fi network (net/dhcpd.h has what it answers;
// docs/design/access-point.md §7). It answers only clients that the chip has let in. Their list takes a
// request to the chip, which nothing here makes: a message from a client that isn't on the last list
// waits, one at a time, until the main loop has read it again (net/wifi_ap.c).
//
// lwIP's lock is held for every call.

#ifndef SOS_AP_DHCP_H
#define SOS_AP_DHCP_H

#include <stdbool.h>
#include <stdint.h>

#include "net/dhcpd.h"

struct netif;

// n has its address. clients: how many the chip takes. domain: what the names there end in. routes: the board
// is their way to other networks. False: no
// socket or memory for one.
// Its tables, for as long as the network is to run: taken before the driver adds the interface, given back
// after it removed it, both from the main loop and not under lwIP's lock. Calling either again is harmless.
bool ap_dhcp_alloc(void);
void ap_dhcp_free(void);

bool ap_dhcp_open(struct netif *n, unsigned clients, const char *own_name, const char *domain,
                  bool routes);
// Before n is removed: a socket left over could answer on another interface that gets its number.
void ap_dhcp_close(void);

// The board has another name now.
void ap_dhcp_rename(const char *own_name);

// Does a message wait for the list?
bool ap_dhcp_waits(void);
// The clients the chip has. Answers what waits, or drops it.
void ap_dhcp_clients(const uint8_t (*macs)[6], unsigned n);

// What the log should say, the oldest first; false: nothing. what: DHCPD_NEW, _FULL or _IN_USE; or
// DHCPD_NOTHING, for how many were left out, as a client can cause any number of them.
typedef struct {
    dhcpd_what_t what;
    dhcpd_lease_t lease;                    // for DHCPD_NEW and _IN_USE
    unsigned missed;                        // for DHCPD_NOTHING
} ap_dhcp_news_t;
bool ap_dhcp_news(ap_dhcp_news_t *out);

// The leases, and the time to judge them by; NULL: closed.
const dhcpd_t *ap_dhcp_table(uint32_t *now_s);

// The lease of a client; false: it has none.
bool ap_dhcp_lease(const uint8_t mac[6], dhcpd_lease_t *out);

#endif
