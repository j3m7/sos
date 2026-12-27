// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How long the Wi-Fi chip waits for the first message of the key exchange (net/wifi.c sets it).
//
// After the association the access point starts the key exchange; the chip, which does the
// exchange itself, waits for that first message and gives the round up when it doesn't come.
// The driver sets that wait to 5 s at every join request and joins again by itself after a round
// given up. An access point that now and then never starts the exchange (src/net/README.md,
// "The wait for the key exchange") costs the 5 s each time, though the message, when it comes,
// comes within some tens of milliseconds. So the first round of a join request waits
// WIFI_KEYWAIT_FIRST_MS only, and every later round the driver's 5 s again: an access point
// that is honestly slow with the message gets through in the second round, as before. (The
// chip is taken to use the value for every message of the exchange, so the first round's later
// messages have the short wait too. And "every later round" needs the main loop to look in time: see
// WIFI_KEYWAIT_FRESH_MS.)
//
// The wait is only ever set while the chip isn't waiting: right after a join request (the
// association is 0.7 s away or more), when a round has just been given up (the next one begins
// over a second later), and when the link is up. Whether the chip keeps a running wait when
// the value changes under it isn't known, so that is never tried.
//
// Pure C: no Pico SDK dependency.

#ifndef SOS_WIFI_KEYWAIT_H
#define SOS_WIFI_KEYWAIT_H

#include <stdbool.h>
#include <stdint.h>

#define WIFI_KEYWAIT_FIRST_MS 1000
#define WIFI_KEYWAIT_LATER_MS 5000      // the driver's CYW_EAPOL_KEY_TIMEOUT
// A round given up is acted on only if the chip was still seen waiting this short a time ago:
// the next round begins about 1.5 s after one is given up (measured), and a main loop that
// stood still longer than this may be looking at it already. Then nothing is set and the next
// round is short as well; the round after it is watched in the same way.
#define WIFI_KEYWAIT_FRESH_MS 800

typedef struct {
    uint8_t phase;
    uint32_t seen_ms;       // when the chip was last seen waiting for the first message
} wifi_keywait_t;

// A join request has just gone to the chip (the driver set its 5 s with it). Returns the wait
// to set now, in ms.
unsigned wifi_keywait_join(wifi_keywait_t *k);

// Call often while joining (every 100 ms). waiting: the chip is associated and the keys aren't
// there yet. up: the link is up (the keys are there). Returns the wait to set now, in ms, or 0
// for none.
unsigned wifi_keywait_poll(wifi_keywait_t *k, uint32_t now_ms, bool waiting, bool up);

// While connected the chip may associate again by itself, after the access point sent it away. If the
// access point then never starts the key exchange, nothing gets through, the driver tries again without
// end, and the link counts as up all along. A new join request, after leaving, gets the keys.
#define WIFI_KEYWAIT_LOST_MS 3000       // the keys come within some tens of milliseconds

// Call about every second while connected. *since: 0 at the start. True: waiting for so long that the
// link is as good as lost.
bool wifi_keywait_lost(uint32_t *since, uint32_t now_ms, bool waiting);

#endif
