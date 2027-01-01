// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The channel for the board's own Wi-Fi network when nobody has set one: the least busy of 1, 6 and 11,
// the three that don't overlap, by what a scan heard (docs/design/access-point.md §9).
//
// A scan hears who is there, not how much they send. An access point with several names counts once for
// each, as each has an address of its own.
//
// Pure C, host tested (tests/test_ap_channel.c).

#ifndef SOS_AP_CHANNEL_H
#define SOS_AP_CHANNEL_H

#include "net/wifi_names.h"

// 1, 6 or 11. Nothing heard, or no difference: 6, then 1.
unsigned ap_channel_pick(const wifi_station_t *heard, unsigned count);

#endif
