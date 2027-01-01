// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/ap_channel.c: the least busy of 1, 6 and 11, from what a scan heard.

#include "test.h"

#include "net/ap_channel.h"

#define AP(ch, dbm)         {.channel = ch, .rssi = dbm}
#define WIDE(ch, and, dbm)  {.channel = ch, .second = and, .rssi = dbm}
#define PICK(...) pick((const wifi_station_t[]){__VA_ARGS__}, \
                       sizeof((const wifi_station_t[]){__VA_ARGS__}) / sizeof(wifi_station_t))

static unsigned pick(const wifi_station_t *heard, unsigned count) {
    return ap_channel_pick(heard, count);
}

TEST(nothing_heard) {
    CHECK_EQ(ap_channel_pick(NULL, 0), 6);
}

TEST(a_free_one) {
    CHECK_EQ(PICK(AP(6, -50)), 1);
    CHECK_EQ(PICK(AP(1, -50)), 6);
    CHECK_EQ(PICK(AP(11, -50)), 6);
    CHECK_EQ(PICK(AP(6, -50), AP(1, -80)), 11);
    CHECK_EQ(PICK(AP(6, -50), AP(11, -80)), 1);
    CHECK_EQ(PICK(AP(1, -50), AP(11, -50)), 6);
}

TEST(all_taken) {
    CHECK_EQ(PICK(AP(1, -50), AP(6, -50), AP(11, -80)), 11);               // the weakest
    CHECK_EQ(PICK(AP(1, -60), AP(1, -60), AP(6, -60), AP(6, -60), AP(11, -60)), 11);    // the fewest
    CHECK_EQ(PICK(AP(1, -40), AP(6, -40), AP(11, -90), AP(11, -90), AP(11, -90)), 11);  // far ones count less
    CHECK_EQ(PICK(AP(1, -60), AP(6, -60), AP(11, -60)), 6);                // no difference
}

TEST(beside_the_three) {
    CHECK_EQ(PICK(AP(4, -50)), 11);                     // on 1 and on 6
    CHECK_EQ(PICK(AP(8, -50)), 1);
    CHECK_EQ(PICK(AP(3, -50), AP(11, -50)), 6);         // nearer to 1
    CHECK_EQ(PICK(AP(13, -50), AP(6, -50)), 1);         // heard, though not for every country
}

TEST(forty_mhz) {
    CHECK_EQ(PICK(WIDE(1, 5, -50)), 11);
    CHECK_EQ(PICK(WIDE(11, 7, -50)), 1);
    CHECK_EQ(PICK(WIDE(1, 5, -50), AP(11, -80)), 11);   // 6 is no way out
    CHECK_EQ(PICK(AP(1, -50), AP(11, -80)), 6);         // as it is from one 20 MHz wide
}

TEST(strange_readings) {
    CHECK_EQ(PICK(AP(0, -50), AP(14, 20), AP(255, -50)), 6);
    CHECK_EQ(PICK(AP(6, -32768), AP(1, 32767)), 11);
    wifi_station_t many[WIFI_STATIONS_MAX];
    for (unsigned i = 0; i < WIFI_STATIONS_MAX; i++)
        many[i] = (wifi_station_t)AP((uint8_t)(i % 2 ? 6 : 11), 0);
    CHECK_EQ(ap_channel_pick(many, WIFI_STATIONS_MAX), 1);
}

TEST_MAIN(RUN(nothing_heard); RUN(a_free_one); RUN(all_taken); RUN(beside_the_three); RUN(forty_mhz);
          RUN(strange_readings);)
