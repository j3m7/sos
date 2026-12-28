// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_names.c: the network names a scan saw, for Tab, and the access
// points, for `wifi scan`.

#include "net/wifi_names.h"
#include "test.h"

static wifi_name_t list[WIFI_NAMES_MAX];
static unsigned count;

static void add(const char *ssid, int rssi) {
    wifi_names_add(list, &count, (const uint8_t *)ssid, strlen(ssid), rssi);
}

TEST(strongest_first_one_entry_a_name) {
    count = 0;
    add("cafe", -70);
    add("home", -40);
    add("cafe", -80);                   // weaker reading: kept at -70
    add("work", -60);
    add("cafe", -50);                   // stronger: moves up
    CHECK_EQ(count, 3);
    CHECK(!strcmp(list[0].ssid, "home") && list[0].rssi == -40);
    CHECK(!strcmp(list[1].ssid, "cafe") && list[1].rssi == -50);
    CHECK(!strcmp(list[2].ssid, "work") && list[2].rssi == -60);
}

TEST(hidden_and_odd_names_left_out) {
    count = 0;
    wifi_names_add(list, &count, (const uint8_t *)"", 0, -30);              // hidden
    wifi_names_add(list, &count, (const uint8_t *)"a\0b", 3, -30);          // a NUL inside
    wifi_names_add(list, &count, (const uint8_t *)"123456789012345678901234567890123", 33, -30);
    CHECK_EQ(count, 0);
    wifi_names_add(list, &count, (const uint8_t *)"12345678901234567890123456789012xx", 32, -30);
    CHECK_EQ(count, 1);                 // 32 bytes: the most an SSID has, terminated here
    CHECK_EQ(strlen(list[0].ssid), 32);
}

TEST(a_prefix_is_another_name) {
    count = 0;
    add("net", -50);
    add("net2", -60);
    wifi_names_add(list, &count, (const uint8_t *)"net2xyz", 3, -40);       // "net", stronger
    CHECK_EQ(count, 2);
    CHECK(!strcmp(list[0].ssid, "net") && list[0].rssi == -40);
}

TEST(full_list_keeps_the_strongest) {
    count = 0;
    char name[8];
    for (int i = 0; i < WIFI_NAMES_MAX; i++) {
        snprintf(name, sizeof(name), "n%d", i);
        add(name, -50 - i);             // n0 -50 ... n15 -65
    }
    CHECK_EQ(count, WIFI_NAMES_MAX);
    add("weak", -90);                   // weaker than all: not taken
    CHECK_EQ(count, WIFI_NAMES_MAX);
    for (unsigned i = 0; i < count; i++)
        CHECK(strcmp(list[i].ssid, "weak"));
    add("strong", -20);                 // pushes out the weakest (n15)
    CHECK_EQ(count, WIFI_NAMES_MAX);
    CHECK(!strcmp(list[0].ssid, "strong"));
    CHECK(!strcmp(list[WIFI_NAMES_MAX - 1].ssid, "n14"));
    for (unsigned i = 1; i < count; i++)
        CHECK(list[i - 1].rssi >= list[i].rssi);
}

// --- the access points, for `wifi scan` ---------------------------------------------------------

static wifi_station_t aps[WIFI_STATIONS_MAX];
static unsigned ap_count;
static bool ap_full;

static const uint8_t *mac(unsigned n) {
    static uint8_t b[6];
    b[0] = 0x02; b[1] = 0; b[2] = 0; b[3] = 0; b[4] = (uint8_t)(n >> 8); b[5] = (uint8_t)n;
    return b;
}

static void heard(unsigned n, const char *ssid, size_t len, unsigned channel, int rssi) {
    wifi_stations_add(aps, &ap_count, &ap_full, mac(n), (const uint8_t *)ssid, len, channel, 0, 4, rssi);
}

static bool is(unsigned i, unsigned n, const char *name, unsigned channel, int rssi) {
    char shown[WIFI_NAME_LEN_MAX + 1];
    wifi_station_name(&aps[i], shown);
    return !memcmp(aps[i].bssid, mac(n), 6) && !strcmp(shown, name) &&
           aps[i].channel == channel && aps[i].rssi == rssi;
}

static void forget(void) {
    memset(aps, 0xa5, sizeof(aps));     // nothing may be read that wasn't written
    ap_count = 0;
    ap_full = false;
}

TEST(one_entry_an_address_strongest_first) {
    forget();
    heard(1, "home", 4, 4, -70);
    heard(2, "home", 4, 11, -40);       // the same network from another access point
    heard(3, "cafe", 4, 6, -60);
    CHECK_EQ(ap_count, 3);
    CHECK(is(0, 2, "home", 11, -40) && is(1, 3, "cafe", 6, -60) && is(2, 1, "home", 4, -70));
    heard(1, "home", 4, 3, -75);        // weaker, heard from the next channel: nothing changes
    CHECK(ap_count == 3 && is(2, 1, "home", 4, -70));
    heard(1, "home", 4, 4, -50);        // stronger: moves up, with that reading's channel
    CHECK(ap_count == 3 && is(1, 1, "home", 4, -50) && is(2, 3, "cafe", 6, -60));
    CHECK(!ap_full);
}

TEST(the_channel_an_access_point_is_on) {
    uint8_t ch, second;
    wifi_station_channels(6, true, 6, &ch, &second);    // 20 MHz
    CHECK(ch == 6 && second == 0);
    wifi_station_channels(6, true, 4, &ch, &second);    // 40 MHz, on 4 and using 8
    CHECK(ch == 4 && second == 8);
    wifi_station_channels(9, true, 11, &ch, &second);   // 40 MHz, on 11 and using 7
    CHECK(ch == 11 && second == 7);
    wifi_station_channels(6, false, 4, &ch, &second);   // not 802.11n: no primary channel given
    CHECK(ch == 6 && second == 0);
    wifi_station_channels(6, true, 0, &ch, &second);    // nonsense is not believed
    CHECK(ch == 6 && second == 0);
    wifi_station_channels(6, true, 11, &ch, &second);
    CHECK(ch == 6 && second == 0);
    wifi_station_channels(3, true, 200, &ch, &second);
    CHECK(ch == 3 && second == 0);
    forget();
    wifi_stations_add(aps, &ap_count, &ap_full, mac(1), (const uint8_t *)"wide", 4, 4, 8, 4, -50);
    CHECK(ap_count == 1 && aps[0].channel == 4 && aps[0].second == 8);
    wifi_stations_add(aps, &ap_count, &ap_full, mac(1), (const uint8_t *)"wide", 4, 4, 0, 12, -40);
    CHECK(ap_count == 1 && aps[0].second == 0);         // the stronger reading's
}

TEST(a_hidden_network_and_its_name) {
    forget();
    heard(1, "", 0, 1, -50);                    // no bytes
    heard(2, "\0\0\0\0", 4, 6, -60);            // or NUL bytes, as many as the name has
    CHECK(ap_count == 2 && wifi_station_hidden(&aps[0]) && wifi_station_hidden(&aps[1]));
    heard(2, "quiet", 5, 6, -80);               // a weaker reading that has the name: taken,
    CHECK(is(1, 2, "quiet", 6, -60));           // the signal and the place stay
    CHECK(!wifi_station_hidden(&aps[1]));
    heard(2, "\0\0\0\0\0", 5, 6, -45);          // stronger without it: the name stays
    CHECK(is(0, 2, "quiet", 6, -45) && is(1, 1, "", 1, -50));
    heard(3, "a", 1, 6, -90);
    CHECK(ap_count == 3 && !wifi_station_hidden(&aps[2]));
}

TEST(a_strangers_name_cant_reach_the_terminal_or_forge_a_line) {
    forget();
    heard(1, "a\nb\rc\033[2Jd\x7f" "e\tf\0g", 16, 1, -50);
    char shown[WIFI_NAME_LEN_MAX + 1];
    wifi_station_name(&aps[0], shown);
    CHECK(!strcmp(shown, "a.b.c.[2Jd.e.f.g"));
    CHECK(!wifi_station_hidden(&aps[0]));
    heard(2, "caf\xc3\xa9 \xff", 7, 1, -60);   // above ASCII: as sent (the shell filters those)
    wifi_station_name(&aps[1], shown);
    CHECK(!strcmp(shown, "caf\xc3\xa9 \xff"));
    // 32 bytes, the most: all shown, and terminated
    heard(3, "12345678901234567890123456789012", 32, 1, -70);
    wifi_station_name(&aps[2], shown);
    CHECK_EQ(strlen(shown), 32);
    heard(4, "123456789012345678901234567890123", 33, 1, -20);  // a broken frame: left out
    CHECK_EQ(ap_count, 3);
}

TEST(a_full_list_keeps_the_strongest_and_says_so) {
    forget();
    for (unsigned i = 0; i < WIFI_STATIONS_MAX; i++)
        heard(i, "n", 1, 1 + i % 13, -40 - (int)i);     // -40 ... -87
    CHECK(ap_count == WIFI_STATIONS_MAX && !ap_full);
    heard(7, "n", 1, 8, -30);                   // one of the list: no news about room
    CHECK(ap_count == WIFI_STATIONS_MAX && !ap_full && is(0, 7, "n", 8, -30));
    heard(100, "weak", 4, 1, -95);              // weaker than all: not taken, but it was heard
    CHECK(ap_count == WIFI_STATIONS_MAX && ap_full);
    for (unsigned i = 0; i < ap_count; i++)
        CHECK(memcmp(aps[i].bssid, mac(100), 6));
    heard(101, "strong", 6, 9, -35);            // pushes out the weakest
    CHECK(ap_count == WIFI_STATIONS_MAX && is(1, 101, "strong", 9, -35));
    CHECK(!memcmp(aps[WIFI_STATIONS_MAX - 1].bssid, mac(WIFI_STATIONS_MAX - 2), 6));
    for (unsigned i = 1; i < ap_count; i++)
        CHECK(aps[i - 1].rssi >= aps[i].rssi);
}

TEST_MAIN(
    RUN(strongest_first_one_entry_a_name);
    RUN(hidden_and_odd_names_left_out);
    RUN(a_prefix_is_another_name);
    RUN(full_list_keeps_the_strongest);
    RUN(one_entry_an_address_strongest_first);
    RUN(the_channel_an_access_point_is_on);
    RUN(a_hidden_network_and_its_name);
    RUN(a_strangers_name_cant_reach_the_terminal_or_forge_a_line);
    RUN(a_full_list_keeps_the_strongest_and_says_so);
)
