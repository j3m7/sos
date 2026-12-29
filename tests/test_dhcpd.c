// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dhcpd.c: the DHCP server of the board's own network.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "net/dhcpd.h"
#include "test.h"

#define SELF 0xc0a80401u                    // 192.168.4.1
enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

static dhcpd_t d;
static uint8_t m[600], out[DHCPD_ANSWER];
static size_t len;
static uint32_t now;
static const dhcpd_lease_t *who;

static const uint8_t *mac(unsigned i) {
    static uint8_t a[6];
    const uint8_t b[6] = {0x02, 0, 0, 0, 0, (uint8_t)i};
    memcpy(a, b, 6);
    return a;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void option(uint8_t code, const void *v, size_t n) {
    m[len++] = code;
    m[len++] = (uint8_t)n;
    memcpy(m + len, v, n);
    len += n;
}

static void option32(uint8_t code, uint32_t v) {
    uint8_t b[4];
    put32(b, v);
    option(code, b, 4);
}

static void begin(unsigned client, uint8_t type) {
    memset(m, 0, sizeof(m));
    m[0] = 1, m[1] = 1, m[2] = 6;
    memcpy(m + 4, "xid!", 4);
    m[10] = 0x80;
    memcpy(m + 28, mac(client), 6);
    memcpy(m + 236, "\x63\x82\x53\x63", 4);
    len = 240;
    option(53, &type, 1);
}

static dhcpd_what_t from(unsigned client) {
    m[len++] = 255;
    memset(out, 0xee, sizeof(out));
    return dhcpd_message(&d, now, m, len, mac(client), out, &who);
}

// An option of the answer; NULL: it isn't there.
static const uint8_t *has(uint8_t code, unsigned n) {
    for (size_t at = 240; at < sizeof(out) && out[at] != 255; at += 2u + out[at + 1])
        if (out[at] == code)
            return out[at + 1] == n ? out + at + 2 : NULL;
    return NULL;
}

static uint32_t get32(const uint8_t *p) {
    return p ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3] : 0;
}
static uint8_t type(void) {
    const uint8_t *t = has(53, 1);
    return t ? *t : 0;
}
static uint32_t yours(void) { return get32(out + 16); }

static dhcpd_what_t discover(unsigned client, uint32_t wanted) {
    begin(client, DISCOVER);
    if (wanted)
        option32(50, wanted);
    return from(client);
}

static dhcpd_what_t request(unsigned client, uint32_t server, uint32_t address, uint32_t ciaddr,
                            const char *name) {
    begin(client, REQUEST);
    put32(m + 12, ciaddr);
    if (server)
        option32(54, server);
    if (address)
        option32(50, address);
    if (name)
        option(12, name, strlen(name));
    return from(client);
}

// The usual way; returns the address, 0: none.
static uint32_t joins(unsigned client, const char *name) {
    if (discover(client, 0) != DHCPD_ANSWERED || type() != OFFER)
        return 0;
    uint32_t a = yours();
    return request(client, SELF, a, 0, name) == DHCPD_NEW && type() == ACK && yours() == a ? a : 0;
}

static void start(void) {
    now = 100;
    dhcpd_start(&d, SELF, 24, 10, "sos3", "home.arpa");
}

// The longest domain: every option is there, and the answer keeps its length.
TEST(another_domain) {
    static const char longest[] = "a2345678.b2345678.c2345678.lan";
    CHECK_EQ(strlen(longest), DHCPD_ZONE_MAX);
    now = 100;
    dhcpd_start(&d, SELF, 24, 10, "sos3", longest);
    CHECK(discover(1, 0) == DHCPD_ANSWERED && request(1, SELF, SELF + 9, 0, "dev-1") == DHCPD_NEW);
    CHECK(has(15, DHCPD_ZONE_MAX) && !memcmp(has(15, DHCPD_ZONE_MAX), longest, DHCPD_ZONE_MAX));
    CHECK(has(1, 4) && has(6, 4) && has(51, 4) && has(54, 4));
    d.routes = true;                                        // and with a router it is full
    CHECK(request(1, SELF, SELF + 9, 0, "dev-1") == DHCPD_ANSWERED && get32(has(3, 4)) == SELF);
    CHECK(has(15, DHCPD_ZONE_MAX) && has(6, 4) && out[DHCPD_ANSWER - 1] == 0);
    dhcpd_start(&d, SELF, 24, 10, "sos3", "lan");
    CHECK(discover(1, 0) == DHCPD_ANSWERED && has(15, 3) && !memcmp(has(15, 3), "lan", 3));
}

TEST(a_client_gets_an_address) {
    start();
    CHECK_EQ(discover(1, 0), DHCPD_ANSWERED);
    CHECK_EQ(type(), OFFER);
    CHECK_EQ(yours(), SELF + 9);                            // .10
    CHECK(out[0] == 2 && out[1] == 1 && out[2] == 6 && !memcmp(out + 4, "xid!", 4) && out[10] == 0x80);
    CHECK(!memcmp(out + 28, mac(1), 6) && !memcmp(out + 236, "\x63\x82\x53\x63", 4));
    CHECK(!dhcpd_of(&d, now, mac(1)));                      // an offer is no lease
    CHECK_EQ(request(1, SELF, SELF + 9, 0, "dev-1"), DHCPD_NEW);
    CHECK(type() == ACK && yours() == SELF + 9 && who && !strcmp(who->name, "dev-1"));
    CHECK_EQ(get32(has(1, 4)), 0xffffff00u);
    CHECK_EQ(get32(has(6, 4)), SELF);
    CHECK_EQ(get32(has(51, 4)), DHCPD_LEASE_S);
    CHECK_EQ(get32(has(54, 4)), SELF);
    CHECK(has(15, 9) && !memcmp(has(15, 9), "home.arpa", 9));
    CHECK(!has(3, 4));                                      // no router
    CHECK(dhcpd_of(&d, now, mac(1)) == who);
}

TEST(the_same_one_again) {
    start();
    uint32_t a = joins(1, "a"), b = joins(2, "b");
    CHECK(a && b && a != b);
    CHECK_EQ(request(1, 0, 0, a, NULL), DHCPD_ANSWERED);    // it renews: nothing new, and its name stays
    CHECK(type() == ACK && yours() == a && get32(out + 12) == a && !strcmp(who->name, "a"));
    CHECK(discover(1, 0) == DHCPD_ANSWERED && yours() == a);
    now += DHCPD_LEASE_S + 1;                               // over, and nobody took it
    CHECK(!dhcpd_of(&d, now, mac(1)));
    CHECK_EQ(joins(3, NULL), SELF + 11);                    // one that nobody had goes first
    CHECK_EQ(joins(1, NULL), a);
}

TEST(after_a_restart_of_the_board) {
    start();
    CHECK_EQ(request(1, 0, SELF + 14, 0, "a"), DHCPD_NEW);  // as it had, unknown here
    CHECK(type() == ACK && yours() == SELF + 14);
    CHECK_EQ(request(2, 0, SELF + 14, 0, NULL), DHCPD_ANSWERED);
    CHECK(type() == NAK && !yours() && !has(51, 4) && !has(1, 4));
    CHECK_EQ(request(2, 0, 0xc0a80505u, 0, NULL), DHCPD_ANSWERED);  // of another network
    CHECK_EQ(type(), NAK);
    CHECK_EQ(request(2, 0, SELF, 0, NULL), DHCPD_ANSWERED); // the board's
    CHECK_EQ(type(), NAK);
    CHECK_EQ(request(2, 0, 0, 0, NULL), DHCPD_ANSWERED);
    CHECK_EQ(type(), NAK);
    CHECK_EQ(request(2, 0, 0, SELF + 15, NULL), DHCPD_NEW); // renews one from before
    CHECK_EQ(request(2, SELF, SELF + 16, 0, NULL), DHCPD_ANSWERED);     // wasn't offered
    CHECK_EQ(type(), NAK);
    CHECK_EQ(request(1, 0, SELF + 17, 0, NULL), DHCPD_NEW); // another in place of its own: one each
    CHECK_EQ(request(3, 0, SELF + 14, 0, NULL), DHCPD_NEW);
}

TEST(no_more_than_there_are) {
    start();
    for (unsigned i = 1; i <= 10; i++)
        CHECK(joins(i, NULL));
    CHECK_EQ(discover(11, 0), DHCPD_FULL);
    begin(4, RELEASE);
    put32(m + 12, SELF + 13);                               // not its own
    CHECK_EQ(from(4), DHCPD_NOTHING);
    CHECK_EQ(discover(11, 0), DHCPD_FULL);
    begin(4, RELEASE);
    put32(m + 12, SELF + 12);
    CHECK_EQ(from(4), DHCPD_NOTHING);
    CHECK_EQ(joins(11, NULL), SELF + 12);
    start();                                                // offers nobody takes up
    for (unsigned i = 1; i <= 10; i++)
        CHECK_EQ(discover(i, 0), DHCPD_ANSWERED);
    CHECK_EQ(discover(11, 0), DHCPD_FULL);
    now += DHCPD_OFFER_S;
    CHECK(joins(11, NULL));
}

TEST(clients_that_left) {
    start();
    uint8_t macs[2][6];
    memcpy(macs[0], mac(1), 6);
    memcpy(macs[1], mac(2), 6);
    joins(1, "a"), joins(2, "b");
    dhcpd_clients(&d, now, macs, 1);
    now += DHCPD_GONE_S - 1;
    dhcpd_clients(&d, now, macs, 1);
    CHECK(dhcpd_of(&d, now, mac(2)));
    dhcpd_clients(&d, now, macs, 2);                        // back in time
    now += DHCPD_GONE_S;
    dhcpd_clients(&d, now, macs, 1);
    CHECK(dhcpd_of(&d, now, mac(2)));
    now += DHCPD_GONE_S;
    dhcpd_clients(&d, now, macs, 1);
    CHECK(!dhcpd_of(&d, now, mac(2)) && dhcpd_of(&d, now, mac(1)));
    CHECK(joins(3, "b") && !strcmp(who->name, "b"));        // its name is free too
}

TEST(names) {
    start();
    joins(1, "Dev-1");
    CHECK(!strcmp(who->name, "Dev-1"));
    CHECK(joins(2, "dev-1") && !who->name[0]);              // taken, whatever the case
    CHECK(joins(3, "SOS3") && !who->name[0]);               // the board's
    CHECK(joins(4, "localhost") && !who->name[0]);
    CHECK(request(4, 0, 0, yours(), "WPAD") == DHCPD_ANSWERED && !who->name[0]);
    CHECK(request(4, 0, 0, yours(), "isatap") == DHCPD_ANSWERED && !who->name[0]);
    CHECK(joins(5, "a b") && !who->name[0]);
    CHECK(joins(6, "x.home.arpa") && !who->name[0]);
    CHECK(joins(7, "abcdefghijklmnopqrstuvwxyz1234567") && !who->name[0]);      // 33
    begin(8, REQUEST);
    option32(50, SELF + 16);
    option(12, "nul\0", 4);
    CHECK(from(8) == DHCPD_NEW && !strcmp(who->name, "nul"));
    begin(9, REQUEST);
    option32(50, SELF + 17);
    option(12, "a\0b", 3);
    CHECK(from(9) == DHCPD_NEW && !who->name[0]);
}

TEST(an_address_in_use) {
    start();
    for (unsigned i = 1; i <= 3; i++) {
        uint32_t a = joins(i, NULL);
        begin(i, DECLINE);
        option32(50, a);
        CHECK_EQ(from(i), DHCPD_NOTHING);                   // not said to whom
        begin(i, DECLINE);
        option32(54, SELF);
        option32(50, a);
        CHECK_EQ(from(i), DHCPD_IN_USE);
        CHECK_EQ(who->address, a);
        CHECK_EQ(who->state == DHCPD_DECLINED, i < 3);      // two at a time
        CHECK_EQ(request(9, 0, a, 0, NULL) == DHCPD_NEW, i == 3);
    }
    now += DHCPD_DECLINED_S;
    CHECK_EQ(request(8, 0, SELF + 9, 0, NULL), DHCPD_NEW);
}

TEST(what_gets_no_answer) {
    start();
    static const struct { size_t at; uint8_t v; } bad[] = {
        {0, 2}, {1, 6}, {2, 16}, {24, 10}, {28, 4}, {33, 9}, {236, 0}};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        begin(1, DISCOVER);
        m[bad[i].at] = bad[i].v;
        CHECK_EQ(from(1), DHCPD_NOTHING);
    }
    begin(1, DISCOVER);
    CHECK_EQ(from(2), DHCPD_NOTHING);                       // in another's name
    for (size_t n = 0; n < 243; n++) {                      // cut, the type's option too
        begin(1, DISCOVER);
        CHECK_EQ(dhcpd_message(&d, now, m, n, mac(1), out, &who), DHCPD_NOTHING);
    }
    begin(1, DISCOVER);
    m[len++] = 12, m[len++] = 200;                          // an option longer than the message
    CHECK_EQ(dhcpd_message(&d, now, m, len, mac(1), out, &who), DHCPD_NOTHING);
    for (unsigned t = 0; t < 256; t++) {
        begin(1, (uint8_t)t);
        dhcpd_what_t w = from(1);
        CHECK_EQ(w == DHCPD_ANSWERED, t == DISCOVER || t == REQUEST || t == INFORM);
    }
    CHECK_EQ(discover(1, 0), DHCPD_ANSWERED);               // it takes another server's offer
    CHECK_EQ(request(1, SELF + 200, SELF + 9, 0, NULL), DHCPD_NOTHING);
    CHECK(discover(2, SELF + 9) == DHCPD_ANSWERED && yours() == SELF + 9);
}

TEST(inform) {
    start();
    begin(1, INFORM);
    put32(m + 12, SELF + 40);
    CHECK_EQ(from(1), DHCPD_ANSWERED);
    CHECK(type() == ACK && !yours() && !has(51, 4) && get32(has(6, 4)) == SELF);
    CHECK(!dhcpd_of(&d, now, mac(1)));
}

TEST(every_network_that_can_be_set) {
    for (unsigned prefix = 24; prefix <= 28; prefix++) {
        uint32_t size = 1u << (32 - prefix), net = 0xc0a80400u;
        for (uint32_t self = net + 1; self < net + size - 1; self++) {
            dhcpd_start(&d, self, (uint8_t)prefix, 10, "sos", "home.arpa");
            unsigned n = 0;
            for (unsigned i = 0; i < DHCPD_LEASES; i++) {
                uint32_t a = d.lease[i].address;
                n += a != 0;
                CHECK(!a || (a > net && a < net + size - 1 && a != self));
            }
            CHECK_EQ(n, 10);
        }
    }
    dhcpd_start(&d, SELF, 28, 99, "sos", "home.arpa");
    CHECK(d.lease[12].address && !d.lease[13].address);     // 13 besides the board
}

TEST(a_declined_one_comes_last) {
    dhcpd_start(&d, SELF, 24, 10, "sos", "home.arpa");
    uint32_t seen[5];
    for (unsigned i = 0; i < 5; i++) {      // one client, and every address it gets is in use
        CHECK_EQ(discover(1, 0), DHCPD_ANSWERED);
        seen[i] = yours();
        for (unsigned k = 0; k < i; k++)
            CHECK(seen[k] != seen[i]);
        begin(1, DECLINE);
        option32(54, SELF);
        option32(50, seen[i]);
        CHECK_EQ(from(1), DHCPD_IN_USE);
    }
}

TEST(where_an_answer_goes) {
    dhcpd_start(&d, SELF, 24, 10, "sos", "home.arpa");
    discover(1, 0);
    uint32_t a = yours();
    CHECK_EQ(dhcpd_to(&d, out), 0);
    request(1, SELF, a, 0, "");
    CHECK(type() == ACK && !dhcpd_to(&d, out));         // it doesn't use it yet
    request(1, 0, 0, a, "");
    CHECK(type() == ACK && dhcpd_to(&d, out) == a);     // renewed
    request(1, 0, 0, a + 100, "");
    CHECK(type() == NAK && !dhcpd_to(&d, out));
    static const struct { uint32_t has; bool to; } by_hand[] = {
        {SELF + 4, true}, {SELF, false}, {SELF - 1, false}, {SELF + 254, false}, {0x08080808, false}, {0, false}};
    for (unsigned i = 0; i < sizeof(by_hand) / sizeof(by_hand[0]); i++) {
        begin(2, INFORM);
        put32(m + 12, by_hand[i].has);
        CHECK_EQ(from(2), DHCPD_ANSWERED);
        CHECK_EQ(dhcpd_to(&d, out), by_hand[i].to ? by_hand[i].has : 0);
    }
}

TEST(the_board_has_another_name) {
    dhcpd_start(&d, SELF, 24, 10, "sos", "home.arpa");
    uint32_t a = joins(1, "dev");
    CHECK(a && joins(2, "other"));
    dhcpd_rename(&d, "Dev");
    CHECK_EQ(dhcpd_address(&d, now, "dev", 3), SELF);
    CHECK(!dhcpd_of(&d, now, mac(1))->name[0] && dhcpd_address(&d, now, "other", 5));
    CHECK(request(1, 0, 0, a, "dev") == DHCPD_ANSWERED && !who->name[0]);
    CHECK(request(1, 0, 0, a, "sos") == DHCPD_ANSWERED && !strcmp(who->name, "sos"));     // free now
}

TEST(some_are_left_for_addresses_by_hand) {
    for (uint32_t self = SELF; self < SELF + 14; self++) {
        dhcpd_start(&d, self, 28, 10, "sos", "home.arpa");
        for (unsigned i = 0; i < 10; i++)
            CHECK(d.lease[i].address >= SELF + 3 && d.lease[i].address < SELF + 14 && d.lease[i].address != self);
    }
}

TEST_MAIN(RUN(a_client_gets_an_address); RUN(another_domain); RUN(the_same_one_again); RUN(after_a_restart_of_the_board);
          RUN(no_more_than_there_are); RUN(clients_that_left); RUN(names); RUN(an_address_in_use);
          RUN(what_gets_no_answer); RUN(inform); RUN(every_network_that_can_be_set); RUN(a_declined_one_comes_last);
          RUN(where_an_answer_goes); RUN(some_are_left_for_addresses_by_hand);
          RUN(the_board_has_another_name);)
