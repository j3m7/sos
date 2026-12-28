// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a Wi-Fi access point asks of who joins it, read from its beacon as a scan hands it over, and with
// which of WPA2 and WPA3 the board joins a saved network (src/net/README.md, "WPA2 or WPA3"). The driver
// says "WPA2" of both.
//
// Pure C: no Pico SDK dependency.

#ifndef SOS_WIFI_SEC_H
#define SOS_WIFI_SEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/wifi_pick.h"

// What is on offer, one bit each; 0: not known.
#define WIFI_SEC_OPEN  1u
#define WIFI_SEC_OLD   2u       // WPA or WEP
#define WIFI_SEC_WPA2  4u       // with a passphrase
#define WIFI_SEC_WPA3  8u       // with a passphrase (SAE)
#define WIFI_SEC_OTHER 16u      // needs something else than a passphrase, such as a user's login

// From the beacon's elements (`len` bytes at `ies`: a stranger's, any bytes) and its privacy bit.
uint8_t wifi_sec_read(const uint8_t *ies, size_t len, bool privacy);

// For a list: "WPA2", "WPA2+WPA3", "open", ...; "?" if not known.
const char *wifi_sec_name(uint8_t offers);

typedef enum { WIFI_JOIN_WPA2, WIFI_JOIN_WPA3, WIFI_JOIN_NOT } wifi_join_t;

// How to join a network with a passphrase, of which the scan saw `offers` (all its access points'
// together, 0: none seen).
// had_wpa3: it was joined with WPA3 before. It isn't joined with less again (WIFI_JOIN_NOT): an access
//   point with its name that offers WPA2 only may be there to collect what a passphrase can be guessed from.
// prefer_wpa3: WPA3 where both are on offer, else WPA2.
// guess_wpa3: what to try when nothing is known.
wifi_join_t wifi_sec_choose(uint8_t offers, bool had_wpa3, bool prefer_wpa3, bool guess_wpa3);

// Take network net's access points that can't be joined this way out of the list. Returns how many
// entries are left.
unsigned wifi_sec_keep(wifi_ap_t *aps, unsigned n, unsigned net, wifi_join_t how);

#endif
