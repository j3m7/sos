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
#define WIFI_SEC_OLD   2u       // WPA or WEP: not joined
#define WIFI_SEC_WPA2  4u       // with a passphrase
#define WIFI_SEC_WPA3  8u       // with a passphrase (SAE)
#define WIFI_SEC_OTHER 16u      // needs something else than a passphrase, such as a user's login

// From the beacon's elements (`len` bytes at `ies`: a stranger's, any bytes) and its privacy bit. One that ends
// in the middle of an element is "not known" rather than WPA or WEP: what it lacks may be the WPA2.
uint8_t wifi_sec_read(const uint8_t *ies, size_t len, bool privacy);

// For a list: "WPA2", "WPA2+WPA3", "open", ...; "?" if not known.
const char *wifi_sec_name(uint8_t offers);

typedef enum { WIFI_JOIN_WPA2, WIFI_JOIN_WPA3, WIFI_JOIN_NOT } wifi_join_t;

// How to join a network with a passphrase, of which the scan saw `offers` (all its access points'
// together, 0: none seen): with WPA3 where that is on offer.
// Only WPA or WEP on offer: WIFI_JOIN_NOT.
// had_wpa3: it was joined with WPA3 before. It isn't joined with less again (WIFI_JOIN_NOT): an access
//   point with its name that offers WPA2 only may be there to collect what a passphrase can be guessed from.
// try_other: the usual choice has failed. Without WPA3 before, the other one gets a turn where both are on offer
//   (some access point's WPA3 may not work with this chip) or nothing is known (WPA2 is the usual one there).
wifi_join_t wifi_sec_choose(uint8_t offers, bool had_wpa3, bool try_other);

// Take network net's access points that can't be joined this way out of the list. Returns how many
// entries are left.
unsigned wifi_sec_keep(wifi_ap_t *aps, unsigned n, unsigned net, wifi_join_t how);

// Whether the network joined is still what it was. The chip passes over an access point with the network's
// name if its security isn't what was asked for, and says so (event PRUNE, reason 8). The driver would then
// ask for WPA and join again by name, at each such event, and go on calling the link up: it never hears of
// it. Once in, such an event about the board's own access point, or after that sent the board away, means
// that the network has changed: it is to be joined anew. One about another access point means nothing:
// anybody can put one up.
typedef struct {
    uint8_t ap[6];              // the access point the chip is with
    bool in, away;              // in since the last join request; sent away since, and not back
    volatile bool changed;
} wifi_watch_t;
typedef struct {                // one of the chip's events, the driver's numbers
    unsigned interface, type, status, reason, flags;
    const uint8_t *address;     // 6 bytes
} wifi_event_t;
// A join request goes to the chip.
void wifi_watch_join(wifi_watch_t *w);
// An event has come. False: not for the driver.
bool wifi_watch_event(wifi_watch_t *w, const wifi_event_t *e);

// The chip gives a WPA3 connection's key 12 hours, then ends the connection and logs in again by
// itself, in some 1.4 s. The driver clears its join state at that and never counts the login (fixed
// upstream in cyw43-driver #176). ms after the end, this mends *join_state (cyw43_state's) so that
// the driver does, and says what to do. link_up: the driver has set the link up again.
typedef enum {
    WIFI_RELOGIN_WAIT,          // the chip is at it, or may still begin
    WIFI_RELOGIN_IN,            // it is in and the driver missed it: set the link up
    WIFI_RELOGIN_NO,            // it isn't, or was refused: join anew
} wifi_relogin_t;
#define WIFI_RELOGIN_BEGIN_MS 2500u     // by then the access point has let it in
#define WIFI_RELOGIN_END_MS   5000u     // by then it has its keys, and the board is connected
wifi_relogin_t wifi_sec_relogin(uint32_t *join_state, bool link_up, uint32_t ms);

#endif
