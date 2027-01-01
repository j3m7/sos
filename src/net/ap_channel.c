// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_channel.h"

#define WHOLE   4u              // an access point right on the channel

// How much of a signal on channel `a` is heard on `b`, of WHOLE: 20 MHz wide, 5 MHz between channels.
static unsigned overlap(unsigned a, unsigned b) {
    static const uint8_t by_distance[] = {WHOLE, WHOLE, 3, 2, 1};
    unsigned d = a > b ? a - b : b - a;
    return d < sizeof(by_distance) ? by_distance[d] : 0;
}

// Near ones count more: 1 at -95 dBm, where the chip hears hardly anything, to 61 at -35.
static unsigned strength(int rssi) {
    return rssi <= -95 ? 1 : rssi >= -35 ? 61 : (unsigned)(rssi + 96);
}

static unsigned busy(const wifi_station_t *heard, unsigned count, unsigned channel) {
    unsigned sum = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned o = overlap(heard[i].channel, channel);
        if (heard[i].second)                // 40 MHz wide: all between the two as well
            o += overlap(heard[i].second, channel);
        sum += (o < WHOLE ? o : WHOLE) * strength(heard[i].rssi);
    }
    return sum;
}

unsigned ap_channel_pick(const wifi_station_t *heard, unsigned count) {
    static const uint8_t choice[] = {6, 1, 11};
    unsigned best = choice[0], least = busy(heard, count, best);
    for (unsigned i = 1; i < sizeof(choice); i++) {
        unsigned b = busy(heard, count, choice[i]);
        if (b < least) {
            least = b;
            best = choice[i];
        }
    }
    return best;
}
