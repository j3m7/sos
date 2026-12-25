// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's request for an address, sent again before lwIP would (net/wifi.c asks, at the times
// net/wifi_addrask.h gives; src/net/README.md, "Asking for the address again").
//
// lwIP only: no Pico SDK dependency. The caller holds lwIP's lock.

#ifndef SOS_DHCP_AGAIN_H
#define SOS_DHCP_AGAIN_H

#include <stdbool.h>

#include "lwip/netif.h"

// Is the interface waiting for an address from DHCP? That is: up, its link up, no address, and
// its DHCP client has asked for one (a discover, or the request for an offer it took) and has
// no answer. Not with DHCP off or absent (a fixed address), not while DHCP asks to keep or
// renew an address it has.
bool dhcp_again_wanted(const struct netif *n);

// Send that request again now; nothing if !dhcp_again_wanted(n).
//
// It is lwIP's own repeat, brought forward: the client's timer is set to run out and lwIP's
// DHCP tick called, then the repeat count and the timer are put back. So a discover goes out as
// lwIP would repeat it (the same exchange: an answer to any of them counts), and with an offer
// taken it is the request for that offer which goes out, the offer kept. lwIP's own repeats
// come at the times they have without this. (When lwIP has asked for an offer for the last
// time, its repeat is to start over; that is left as lwIP does it, nothing put back.)
//
// The tick is for every interface with a DHCP client: there must be no other (here the Wi-Fi
// station's is the only one; the tunnel's interface has none).
void dhcp_again(struct netif *n);

#endif
