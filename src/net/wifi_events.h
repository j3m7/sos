// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which of the Wi-Fi chip's events its driver gets to see. The driver has one join state, the station's,
// and most events change it without a look at the interface they are for. On the board's own network
// they are about a client, which must not change whether the board counts as joined
// (docs/design/ap-and-station.md §5).
//
// Pure C, host tested (tests/test_wifi_events.c).

#ifndef SOS_WIFI_EVENTS_H
#define SOS_WIFI_EVENTS_H

#include <stdbool.h>

#define WIFI_EVENT_LINK     16u             // the chip's number, and the driver's CYW43_EV_LINK
#define WIFI_EVENT_DEAUTH_IND   6u          // the access point sends the board away
#define WIFI_EVENT_DISASSOC_IND 12u
#define WIFI_EVENT_PRUNE    23u
#define WIFI_REASON_RSN     8u              // of a PRUNE: another security than was asked for
#define WIFI_EVENT_OF_AP    1u              // the interface, CYW43_ITF_AP

// Of the access point's events only the link's: the driver keeps that for each interface.
static inline bool wifi_event_for_driver(unsigned interface, unsigned type) {
    return interface != WIFI_EVENT_OF_AP || type == WIFI_EVENT_LINK;
}

#endif
