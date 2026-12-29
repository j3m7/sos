// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// When the board's own Wi-Fi network may start beside a joined one, which goes first, and on whose
// channel (docs/design/ap-and-station.md §4). There is one radio: the driver sets the channel on the
// station's interface at the start, so that must not happen during a scan or a join.
//
// Pure C, host tested (tests/test_ap_order.c).

#ifndef SOS_AP_ORDER_H
#define SOS_AP_ORDER_H

#include <stdbool.h>
#include <stdint.h>

// For the first round of the saved networks: a LAN in reach is joined by then, as a rule (if not, the channel
// moves once). Shorter than one try for a network that isn't there (30 s), so that the start comes right after
// it and not after the next.
#define AP_ORDER_FIRST_MS   25000u
// A scan ends within seconds, but the driver takes one that the chip never took for running for ever.
#define AP_ORDER_SCAN_MS    60000u

// The station, now.
typedef struct {
    bool joined;                            // connected, with an address
    bool busy;                              // joining, or looking for a network to join
    bool scanning;                          // the chip scans, for whom ever
    bool networks;                          // it has some to join
    bool round_failed;                      // it has tried them all since it was last connected
} ap_station_t;

typedef enum { AP_ORDER_WAIT, AP_ORDER_OWN_CHANNEL, AP_ORDER_JOINED_CHANNEL } ap_order_t;

// alone: the station joins nothing. waited_ms: since the network was to start.
static inline ap_order_t ap_order(const ap_station_t *s, bool alone, uint32_t waited_ms) {
    if (s->busy || (s->scanning && waited_ms < AP_ORDER_SCAN_MS))
        return AP_ORDER_WAIT;
    if (s->joined)
        return AP_ORDER_JOINED_CHANNEL;
    return alone || !s->networks || s->round_failed || waited_ms >= AP_ORDER_FIRST_MS
        ? AP_ORDER_OWN_CHANNEL : AP_ORDER_WAIT;
}

#endif
