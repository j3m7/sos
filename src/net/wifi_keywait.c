// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How long the Wi-Fi chip waits for the first message of the key exchange: see wifi_keywait.h.

#include "net/wifi_keywait.h"

enum {
    KW_IDLE,        // no join request yet, or the driver's wait is back: nothing to do
    KW_FIRST,       // the short wait is set; the chip hasn't been seen associated yet
    KW_WAITING,     // the chip was seen associated, waiting for the first message
};

unsigned wifi_keywait_join(wifi_keywait_t *k) {
    k->phase = KW_FIRST;
    k->seen_ms = 0;
    return WIFI_KEYWAIT_FIRST_MS;
}

unsigned wifi_keywait_poll(wifi_keywait_t *k, uint32_t now_ms, bool waiting, bool up) {
    if (k->phase == KW_IDLE)
        return 0;
    if (up) {                           // keyed: the chip waits for nothing
        k->phase = KW_IDLE;
        return WIFI_KEYWAIT_LATER_MS;
    }
    if (waiting) {
        k->phase = KW_WAITING;
        k->seen_ms = now_ms;
        return 0;
    }
    if (k->phase != KW_WAITING)
        return 0;
    // It was waiting and no longer is, without the link: the round was given up (the driver
    // has asked the chip to join again), or the join failed. Either way no wait is running now,
    // unless this look comes late.
    if (now_ms - k->seen_ms > WIFI_KEYWAIT_FRESH_MS) {
        k->phase = KW_FIRST;            // too late to tell: leave the wait, watch the next round
        return 0;
    }
    k->phase = KW_IDLE;
    return WIFI_KEYWAIT_LATER_MS;
}

bool wifi_keywait_lost(uint32_t *since, uint32_t now_ms, bool waiting) {
    if (!waiting)
        *since = 0;
    else if (!*since)
        *since = now_ms ? now_ms : 1;
    return waiting && (int32_t)(now_ms - *since) >= WIFI_KEYWAIT_LOST_MS;
}
