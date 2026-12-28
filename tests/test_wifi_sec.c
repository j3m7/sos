// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_sec.c: what an access point offers, and WPA2 or WPA3.

#include "net/wifi_sec.h"

#include <stdlib.h>
#include <string.h>

#include "test.h"

#define RSN(n) "\x30" n "\x01\x00" "\x00\x0f\xac\x04"
#define CCMP "\x01\x00" "\x00\x0f\xac\x04"
#define READ(s, privacy) wifi_sec_read((const uint8_t *)(s), sizeof(s) - 1, privacy)

TEST(what_a_beacon_says) {
    CHECK_EQ(READ("", false), WIFI_SEC_OPEN);
    CHECK_EQ(READ("", true), WIFI_SEC_OLD);                                         // WEP
    CHECK_EQ(READ("\x00\x03net\x01\x01\x82", false), WIFI_SEC_OPEN);
    CHECK_EQ(READ("\x00\x03net" RSN("\x14") CCMP "\x01\x00\x00\x0f\xac\x02\x00\x00", true), WIFI_SEC_WPA2);
    CHECK_EQ(READ(RSN("\x14") CCMP "\x01\x00\x00\x0f\xac\x08\xc0\x00", true), WIFI_SEC_WPA3);
    CHECK_EQ(READ(RSN("\x18") CCMP "\x02\x00\x00\x0f\xac\x02\x00\x0f\xac\x08\x80\x00", true),
             WIFI_SEC_WPA2 | WIFI_SEC_WPA3);
    CHECK_EQ(READ(RSN("\x14") CCMP "\x01\x00\x00\x0f\xac\x06\x00\x00", true), WIFI_SEC_WPA2);
    CHECK_EQ(READ(RSN("\x14") CCMP "\x01\x00\x00\x0f\xac\x01\x00\x00", true), WIFI_SEC_OTHER);  // a server
    CHECK_EQ(READ(RSN("\x14") CCMP "\x01\x00\x00\x50\xf2\x08\x00\x00", true), WIFI_SEC_OTHER);  // not its 8
    // Two pairwise ciphers move the rest on; WPA beside WPA2.
    CHECK_EQ(READ(RSN("\x18") "\x02\x00\x00\x0f\xac\x04\x00\x0f\xac\x02\x01\x00\x00\x0f\xac\x08\x00\x00", true),
             WIFI_SEC_WPA3);
    CHECK_EQ(READ("\xdd\x06\x00\x50\xf2\x01\x01\x00" RSN("\x12") CCMP "\x01\x00\x00\x0f\xac\x02", true),
             WIFI_SEC_OLD | WIFI_SEC_WPA2);
    CHECK_EQ(READ("\xdd\x06\x00\x50\xf2\x02\x01\x00", false), WIFI_SEC_OPEN);       // another maker's
}

// A stranger's bytes: cut anywhere, counts that promise more than there is. Each on the heap at its
// exact length, for the sanitizers.
TEST(broken_beacons) {
    static const char whole[] = RSN("\x18") CCMP "\x02\x00\x00\x0f\xac\x02\x00\x0f\xac\x08\x80\x00";
    for (size_t n = 0; n < sizeof(whole); n++) {
        uint8_t *cut = malloc(n + 1);
        CHECK(cut != NULL);
        if (!cut)
            return;
        memcpy(cut, whole, n);
        uint8_t *exact = n ? realloc(cut, n) : cut;
        wifi_sec_read(exact ? exact : cut, n, true);        // the element doesn't fit: none
        if (n > 2 && exact) {
            exact[1] = (uint8_t)(n - 2);                    // it fits, and ends early
            wifi_sec_read(exact, n, true);
        }
        free(exact ? exact : cut);
    }
    CHECK_EQ(READ("\x30\x18\x01\x00", true), WIFI_SEC_OLD);                         // cut: not read
    CHECK_EQ(READ("\x30\x02\x01\x00", true), WIFI_SEC_OTHER);
    CHECK_EQ(READ(RSN("\x0c") "\xff\xff\x00\x0f\xac\x04", true), WIFI_SEC_OTHER);
    CHECK_EQ(READ(RSN("\x12") CCMP "\xff\xff\x00\x0f\xac\x08", true), WIFI_SEC_WPA3);
    CHECK_EQ(READ(RSN("\x0e") CCMP "\x00\x00", true), WIFI_SEC_OTHER);
}

TEST(names) {
    CHECK(!strcmp(wifi_sec_name(0), "?") && !strcmp(wifi_sec_name(WIFI_SEC_OPEN), "open"));
    CHECK(!strcmp(wifi_sec_name(WIFI_SEC_OLD | WIFI_SEC_WPA2), "WPA2"));
    CHECK(!strcmp(wifi_sec_name(WIFI_SEC_WPA2 | WIFI_SEC_WPA3), "WPA2+WPA3"));
    CHECK(!strcmp(wifi_sec_name(WIFI_SEC_WPA3), "WPA3") && !strcmp(wifi_sec_name(WIFI_SEC_OTHER), "other"));
}

TEST(how_to_join) {
    const uint8_t both = WIFI_SEC_WPA2 | WIFI_SEC_WPA3;
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA2, false, false, false), WIFI_JOIN_WPA2);
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA2, false, true, true), WIFI_JOIN_WPA2);
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA3, false, false, false), WIFI_JOIN_WPA3);
    CHECK_EQ(wifi_sec_choose(both, false, false, true), WIFI_JOIN_WPA2);
    CHECK_EQ(wifi_sec_choose(both, false, true, false), WIFI_JOIN_WPA3);
    CHECK_EQ(wifi_sec_choose(0, false, true, false), WIFI_JOIN_WPA2);
    CHECK_EQ(wifi_sec_choose(0, false, false, true), WIFI_JOIN_WPA3);
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_OLD, false, false, false), WIFI_JOIN_WPA2);
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_OTHER, false, false, false), WIFI_JOIN_WPA2);
    // Joined with WPA3 before: with that or not at all, whatever else is said.
    for (unsigned o = 0; o < 32; o++)
        for (unsigned f = 0; f < 4; f++)
            CHECK_EQ(wifi_sec_choose((uint8_t)o, true, f & 1, f & 2),
                     !o || o & WIFI_SEC_WPA3 ? WIFI_JOIN_WPA3 : WIFI_JOIN_NOT);
}

TEST(only_access_points_that_fit) {
    const wifi_ap_t all[] = {{{1}, -40, 0, WIFI_SEC_WPA2}, {{2}, -50, 0, WIFI_SEC_WPA3}, {{3}, -60, 1, WIFI_SEC_WPA2},
                             {{4}, -70, 0, WIFI_SEC_WPA2 | WIFI_SEC_WPA3}, {{5}, -80, 0, 0}};
    wifi_ap_t aps[5];
    memcpy(aps, all, sizeof(all));
    CHECK_EQ(wifi_sec_keep(aps, 5, 0, WIFI_JOIN_WPA3), 4);
    CHECK(aps[0].bssid[0] == 2 && aps[1].bssid[0] == 3 && aps[2].bssid[0] == 4 && aps[3].bssid[0] == 5);
    memcpy(aps, all, sizeof(all));
    CHECK_EQ(wifi_sec_keep(aps, 5, 0, WIFI_JOIN_WPA2), 4);
    CHECK(aps[0].bssid[0] == 1 && aps[1].bssid[0] == 3 && aps[2].bssid[0] == 4 && aps[3].bssid[0] == 5);
    CHECK_EQ(wifi_sec_keep(aps, 0, 0, WIFI_JOIN_WPA3), 0);
}

TEST(the_chip_logs_in_again) {
    // The driver has cleared the state; the events that follow then make it 0xe01, and it sets the link up.
    uint32_t js = 0;
    CHECK_EQ(wifi_sec_relogin(&js, false, 0), WIFI_RELOGIN_WAIT);
    CHECK_EQ(js, 1);
    js |= 0x200;
    CHECK_EQ(wifi_sec_relogin(&js, false, WIFI_RELOGIN_BEGIN_MS), WIFI_RELOGIN_WAIT);
    CHECK_EQ(js, 0x201);
    js = 1;
    CHECK_EQ(wifi_sec_relogin(&js, true, WIFI_RELOGIN_BEGIN_MS), WIFI_RELOGIN_WAIT);
    CHECK_EQ(wifi_sec_relogin(&js, true, WIFI_RELOGIN_END_MS), WIFI_RELOGIN_NO);
    // Looked at late: some events have been, or all.
    js = 0x600;
    CHECK_EQ(wifi_sec_relogin(&js, false, 100), WIFI_RELOGIN_WAIT);
    CHECK_EQ(js, 0x601);
    js = 0xe00;
    CHECK_EQ(wifi_sec_relogin(&js, false, 9000), WIFI_RELOGIN_IN);
    CHECK_EQ(js, 1);
    // Nothing comes, no keys come, or it is refused (failed, no network, bad login).
    js = 0;
    CHECK_EQ(wifi_sec_relogin(&js, false, WIFI_RELOGIN_BEGIN_MS), WIFI_RELOGIN_NO);
    js = 0x601;
    CHECK_EQ(wifi_sec_relogin(&js, false, WIFI_RELOGIN_END_MS), WIFI_RELOGIN_NO);
    for (uint32_t kind = 2; kind <= 4; kind++) {
        js = kind;
        CHECK_EQ(wifi_sec_relogin(&js, false, 0), WIFI_RELOGIN_NO);
        CHECK_EQ(js, kind);
    }
}

TEST_MAIN(RUN(what_a_beacon_says); RUN(broken_beacons); RUN(names); RUN(how_to_join);
          RUN(only_access_points_that_fit);
          RUN(the_chip_logs_in_again);)
