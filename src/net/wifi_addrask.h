// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// When to ask for the network address again while joining (net/wifi.c asks).
//
// lwIP sends its first request for an address (the DHCP discover) the instant the link is up,
// and repeats it 2, then 4, 8 and 16 s later while no answer comes. An access point may not pass
// a station's frames on yet in the first milliseconds after the key exchange: the one measured
// (src/net/README.md, "Asking for the address again") answered that first request in 3 starts
// of 59 and one sent 60 ms or more later within 40 ms. Then nearly every join waits for
// lwIP's first repeat, and a join whose repeat is lost in the air for the next one, seconds
// later.
//
// So while the link is up, DHCP is asking and there is no address, the request is sent again
// WIFI_ADDRASK_FIRST_MS after that was first seen, and then after twice the time each: 50,
// 150, 350, 750, 1550 and 3150 ms. After WIFI_ADDRASK_COUNT of them nothing more is asked
// here. lwIP's own repeats run on beside these, at the times they have without them.
//
// A look that comes late asks once and counts the next time from then, so two are never
// closer than the gap that is due. When the wait ends (an address, the link gone, DHCP no
// longer asking) the count starts over for the next wait: each time the link comes up lwIP asks
// anew as well.
//
// Pure C: no Pico SDK dependency.

#ifndef SOS_WIFI_ADDRASK_H
#define SOS_WIFI_ADDRASK_H

#include <stdbool.h>
#include <stdint.h>

#define WIFI_ADDRASK_FIRST_MS 50
#define WIFI_ADDRASK_COUNT    6

typedef struct {
    bool waiting;           // the wait for an address was seen at the last look
    uint8_t asked;          // how many times this wait has been asked again
    uint32_t next_ms;       // when the next asking is due, while asked < WIFI_ADDRASK_COUNT
} wifi_addrask_t;

// Call often while joining (every 100 ms, and when wifi_addrask_due() says). waiting: the link
// is up, DHCP is asking and there is no address. Returns true when the request is to be sent
// again now.
bool wifi_addrask_poll(wifi_addrask_t *a, uint32_t now_ms, bool waiting);

// How long from now_ms until the next look is wanted for an asking, in ms; UINT32_MAX when
// none is to come.
uint32_t wifi_addrask_due(const wifi_addrask_t *a, uint32_t now_ms);

#endif
