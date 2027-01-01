// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_sec.c: what an access point offers, and WPA2 or WPA3.

#include "net/wifi_events.h"
#include "net/wifi_sec.h"

#include <stdlib.h>
#include <string.h>

#include "test.h"

#define RSN(n) "\x30" n "\x01\x00" "\x00\x0f\xac\x04"
#define CCMP "\x01\x00" "\x00\x0f\xac\x04"
#define READ(s, privacy) wifi_sec_read((const uint8_t *)(s), sizeof(s) - 1, privacy)

TEST(what_a_beacon_says) {
    CHECK_EQ(READ("", false), WIFI_SEC_OPEN);
    CHECK_EQ(READ("\x00\x03net", true), WIFI_SEC_OLD);                              // WEP
    CHECK_EQ(READ("", true), 0);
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
    // Cut in the middle: not known, not WPA or WEP. What was whole counts.
    CHECK_EQ(READ("\x30\x18\x01\x00", true), 0);
    CHECK_EQ(READ("\x00\x03net\x30", true), 0);
    CHECK_EQ(READ("\xdd\x06\x00\x50\xf2\x01\x01\x00" "\x30\x18\x01", true), 0);
    CHECK_EQ(READ("\xdd\x06\x00\x50\xf2\x01\x01\x00", true), WIFI_SEC_OLD);
    CHECK_EQ(READ(RSN("\x14") CCMP "\x01\x00\x00\x0f\xac\x02\x00\x00" "\xdd\x06\x00", true), WIFI_SEC_WPA2);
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
    for (int other = 0; other < 2; other++) {       // the usual choice, and after it has failed
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA2, false, other), WIFI_JOIN_WPA2);
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_OLD, false, other), WIFI_JOIN_NOT);
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_OLD | WIFI_SEC_WPA2, false, other), WIFI_JOIN_WPA2);
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_OTHER, false, other), WIFI_JOIN_WPA2);
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA3, false, other), WIFI_JOIN_WPA3);
        CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA2 | WIFI_SEC_WPA3, false, other),
                 other ? WIFI_JOIN_WPA2 : WIFI_JOIN_WPA3);
        CHECK_EQ(wifi_sec_choose(0, false, other), other ? WIFI_JOIN_WPA3 : WIFI_JOIN_WPA2);
    }
    // Joined with WPA3 before: with that or not at all, whatever else is said.
    for (unsigned o = 0; o < 32; o++)
        for (int other = 0; other < 2; other++)
            CHECK_EQ(wifi_sec_choose((uint8_t)o, true, other),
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
    // An access point with WPA only beside one with WPA2: not that one.
    wifi_ap_t mixed[] = {{{1}, -40, 0, WIFI_SEC_OLD}, {{2}, -50, 0, WIFI_SEC_OLD | WIFI_SEC_WPA2}};
    CHECK_EQ(wifi_sec_keep(mixed, 2, 0, WIFI_JOIN_WPA2), 1);
    CHECK_EQ(mixed[0].bssid[0], 2);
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

// The network joined, and its security (wifi_watch_event()).
static const uint8_t own[6] = {2, 0, 0, 0, 0x49, 0x1e}, other[6] = {2, 0, 0, 0, 0x49, 0x1f};
static wifi_watch_t w;

static bool event(unsigned type, unsigned reason, unsigned flags, const uint8_t *from) {
    return wifi_watch_event(&w, &(wifi_event_t){0, type, 0, reason, flags, from});
}
#define PRUNE(from) event(WIFI_EVENT_PRUNE, WIFI_REASON_RSN, 0, from)

static void get_in(void) {
    wifi_watch_join(&w);
    CHECK(event(WIFI_EVENT_LINK, 0, 1, own));
    CHECK(w.in && !w.changed);
}

// As two boards had it: sent away (reason 7), then PRUNE and "keys set" by turns, without end.
TEST(a_network_that_changes_its_security) {
    get_in();
    CHECK(event(46, 14, 0, own));
    CHECK(event(WIFI_EVENT_DEAUTH_IND, 7, 0, own));
    CHECK(!w.changed);
    for (int i = 0; i < 3; i++) {                   // again and again: the same
        CHECK(!PRUNE(own));                         // the driver would ask for WPA
        CHECK(w.changed);
        CHECK(event(46, 0, 0, own));
    }
    // With a real link down, before or after it: the driver hears that, and the change stays known.
    CHECK(event(WIFI_EVENT_LINK, 2, 0, own) && w.changed);
    get_in();                                       // the next join request forgets it
    CHECK(event(WIFI_EVENT_LINK, 2, 0, own) && !w.changed);
    CHECK(!PRUNE(own) && w.changed);
}

TEST(what_makes_it_a_change) {
    get_in();
    CHECK(!PRUNE(other) && !w.changed);             // another access point with the name: nothing
    CHECK(!PRUNE(own) && w.changed);                // the own one, without a word before
    static const unsigned gone[] = {WIFI_EVENT_DEAUTH_IND, WIFI_EVENT_DISASSOC_IND};
    for (int i = 0; i < 2; i++) {
        get_in();
        CHECK(event(gone[i], 3, 0, own));
        CHECK(!PRUNE(other) && w.changed);          // sent away, and nothing that fits
        get_in();
        CHECK(event(gone[i], 3, 0, own));
        CHECK(event(WIFI_EVENT_LINK, 0, 1, other));  // back in, with another
        CHECK(!PRUNE(own) && !w.changed);
        CHECK(!PRUNE(other) && w.changed);
    }
    // Other reasons and results are the driver's, as before.
    get_in();
    for (unsigned r = 0; r < 20; r++)
        if (r != WIFI_REASON_RSN)
            CHECK(event(WIFI_EVENT_PRUNE, r, 0, own));
    CHECK(wifi_watch_event(&w, &(wifi_event_t){0, WIFI_EVENT_PRUNE, 1, WIFI_REASON_RSN, 0, own}));
    CHECK(!w.changed);
}

// On the board's own network they are about its clients.
TEST(events_of_the_boards_own_network_change_nothing) {
    get_in();
    wifi_watch_t before = w;
    for (unsigned type = 0; type < 100; type++) {
        bool link = type == WIFI_EVENT_LINK;
        CHECK_EQ(wifi_watch_event(&w, &(wifi_event_t){1, type, 0, WIFI_REASON_RSN, 1, other}), link);
        CHECK(w.in == before.in && w.away == before.away && !w.changed && !memcmp(w.ap, own, 6));
    }
}

// The driver would ask for WPA: it never hears of it, and while joining it isn't a change.
TEST(never_wpa) {
    wifi_watch_join(&w);
    for (int i = 0; i < 3; i++)
        CHECK(!PRUNE(own) && !PRUNE(other) && !w.changed);
    CHECK(event(WIFI_EVENT_DEAUTH_IND, 7, 0, own));
    CHECK(!PRUNE(own) && !w.changed);
    get_in();
    CHECK(!PRUNE(own) && w.changed);
}

// Joined anew, with what the scan finds then.
TEST(what_a_changed_network_is_joined_with) {
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA3, false, false), WIFI_JOIN_WPA3);
    CHECK_EQ(wifi_sec_choose(WIFI_SEC_WPA2 | WIFI_SEC_WPA3, true, false), WIFI_JOIN_WPA3);
    // With WPA3 before: never with less.
    static const uint8_t less[] = {WIFI_SEC_WPA2, WIFI_SEC_OLD, WIFI_SEC_OLD | WIFI_SEC_WPA2, WIFI_SEC_OPEN, WIFI_SEC_OTHER};
    for (unsigned i = 0; i < sizeof(less); i++)
        for (int other_turn = 0; other_turn < 2; other_turn++)
            CHECK_EQ(wifi_sec_choose(less[i], true, other_turn), WIFI_JOIN_NOT);
}

TEST_MAIN(RUN(a_network_that_changes_its_security); RUN(what_makes_it_a_change);
          RUN(events_of_the_boards_own_network_change_nothing); RUN(never_wpa);
          RUN(what_a_changed_network_is_joined_with);
          RUN(what_a_beacon_says); RUN(broken_beacons); RUN(names); RUN(how_to_join);
          RUN(only_access_points_that_fit);
          RUN(the_chip_logs_in_again);)
