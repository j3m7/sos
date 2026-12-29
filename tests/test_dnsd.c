// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dnsd.c: what the DNS server of the board's own network says.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "net/dnsd.h"
#include "test.h"

#define SELF 0xc0a80401u                    // 192.168.4.1, "sos"
enum { A = 1, PTR = 12, AAAA = 28, ANY = 255 };
enum { OK = 0, FORMERR = 1, NXDOMAIN = 3, NOTIMP = 4, REFUSED = 5 };

static dhcpd_t d;
static uint8_t m[600], out[DNSD_ANSWER];
static size_t len, got;
static uint32_t now = 100;

static void lease(unsigned i, const char *name) {
    d.lease[i].state = DHCPD_BOUND;
    d.lease[i].until_s = 1000;
    d.lease[i].mac[5] = (uint8_t)(i + 1);
    snprintf(d.lease[i].name, sizeof(d.lease[i].name), "%s", name);
}

static void network(void) {
    dhcpd_start(&d, SELF, 24, 10, "sos", "home.arpa");
    lease(0, "Dev-1");                      // 192.168.4.10
    lease(1, "");
    lease(2, "abcdefghijklmnopqrstuvwxyz-12345");
}

static void question(const char *name, unsigned type) {
    memset(m, 0, sizeof(m));
    m[0] = 0x12, m[1] = 0x34, m[2] = 1, m[5] = 1;
    len = 12;
    while (*name) {
        size_t n = strcspn(name, ".");
        m[len++] = (uint8_t)n;
        memcpy(m + len, name, n);
        len += n;
        name += n + (name[n] == '.');
    }
    m[len++] = 0;
    m[len++] = 0, m[len++] = (uint8_t)type, m[len++] = 0, m[len++] = 1;
}

static int ask(const char *name, unsigned type) {
    question(name, type);
    memset(out, 0xee, sizeof(out));
    got = dnsd_answer(&d, now, m, len, out);
    CHECK(got >= len && got <= sizeof(out));
    CHECK(out[0] == 0x12 && out[1] == 0x34 && (out[2] & 0x81) == 0x81 && !(out[3] & 0xf0));
    CHECK(!memcmp(out + 12, m + 12, len - 12) && out[5] == 1);          // the question comes back
    CHECK(!!(out[2] & 4) == ((out[3] & 15) != REFUSED));
    CHECK(got == len ? out[7] == 0 : out[7] == 1);
    return out[3] & 15;
}

static uint32_t address(void) {
    static const uint8_t head[12] = {0xc0, 12, 0, A, 0, 1, 0, 0, 0, 60, 0, 4};
    if (got != len + 16 || memcmp(out + len, head, 12))
        return 0;
    const uint8_t *p = out + len + 12;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

TEST(names) {
    network();
    static const struct { const char *name; uint32_t is; } known[] = {
        {"sos", SELF}, {"SOS.home.arpa", SELF}, {"dev-1", SELF + 9}, {"DEV-1.Home.ARPA", SELF + 9},
        {"abcdefghijklmnopqrstuvwxyz-12345.home.arpa", SELF + 11}};
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        CHECK_EQ(ask(known[i].name, A), OK);
        CHECK_EQ(address(), known[i].is);
        CHECK_EQ(ask(known[i].name, AAAA), OK);
        CHECK_EQ(got, len);
        CHECK_EQ(ask(known[i].name, ANY), OK);
        CHECK_EQ(got, len);
        CHECK_EQ(dnsd_lookup(&d, now, known[i].name, strlen(known[i].name), true), known[i].is);
        CHECK_EQ(dnsd_lookup(&d, now, known[i].name, strlen(known[i].name), false),
                 strchr(known[i].name, '.') ? known[i].is : 0);
    }
}

TEST(names_it_does_not_have) {
    network();
    static const struct { const char *name; int says; } none[] = {
        {"dev-2.home.arpa", NXDOMAIN}, {"a.dev-1.home.arpa", NXDOMAIN}, {"dev-1.sos.home.arpa", NXDOMAIN},
        {"dev-2", REFUSED}, {"example.com", REFUSED}, {"dev-1.example.com", REFUSED}, {"xhome.arpa", REFUSED},
        {"arpa", REFUSED}, {"", REFUSED}, {"home.arpa", OK}};
    for (unsigned i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        CHECK_EQ(ask(none[i].name, A), none[i].says);
        CHECK_EQ(got, len);
        CHECK_EQ(dnsd_lookup(&d, now, none[i].name, strlen(none[i].name), true), 0);
        CHECK_EQ(dnsd_lookup(&d, now, none[i].name, strlen(none[i].name), false), 0);
    }
    now = 1000;                                         // the lease is over
    CHECK_EQ(ask("dev-1.home.arpa", A), NXDOMAIN);
    CHECK_EQ(ask("10.4.168.192.in-addr.arpa", PTR), NXDOMAIN);
    now = 100;
    d.lease[0].state = DHCPD_OFFERED;                   // not its own yet
    CHECK_EQ(ask("dev-1.home.arpa", A), NXDOMAIN);
}

TEST(a_byte_that_no_name_has) {
    network();
    question("dev-1", A);
    m[15] = 0;                                          // "de\0-1"
    CHECK(dnsd_answer(&d, now, m, len, out) == len && (out[3] & 15) == REFUSED);
    question("sos_home_arpa", A);
    m[16] = m[21] = '.';                                // one label with dots in it
    CHECK(dnsd_answer(&d, now, m, len, out) == len && (out[3] & 15) == REFUSED);
}

// Another domain: its names are here and those of the default are nobody's; nor does it take what only ends
// in the same letters.
TEST(another_domain) {
    static const char longest[] = "a2345678.b2345678.c2345678.lan";
    static const char *const zones[] = {"lan", "bench.lan", "board1.home.arpa", longest};
    for (unsigned i = 0; i < sizeof(zones) / sizeof(zones[0]); i++) {
        network();
        snprintf(d.zone, sizeof(d.zone), "%s", zones[i]);
        char name[80];
        snprintf(name, sizeof(name), "dev-1.%s", zones[i]);
        CHECK(ask(name, A) == OK && got == len + 16);
        CHECK_EQ(dnsd_lookup(&d, now, name, strlen(name), false), SELF + 9);
        snprintf(name, sizeof(name), "dev-2.%s", zones[i]);
        CHECK_EQ(ask(name, A), NXDOMAIN);
        snprintf(name, sizeof(name), "dev-1.x%s", zones[i]);
        CHECK_EQ(ask(name, A), REFUSED);
        CHECK_EQ(ask("dev-1.home.arpa", A), REFUSED);
        CHECK_EQ(dnsd_lookup(&d, now, "dev-1.home.arpa", 15, false), 0);
        CHECK(ask("dev-1", A) == OK && ask(zones[i], A) == OK);
        // The longest name of a client, and the longest question's room is not in use.
        CHECK(ask("12.4.168.192.in-addr.arpa", PTR) == OK && got == len + 12 + 33 + strlen(zones[i]) + 2);
        CHECK(!memcmp(out + got - 5, "\3lan", 5) || i == 2);
    }
}

TEST(from_address_to_name) {
    network();
    CHECK_EQ(ask("10.4.168.192.in-addr.arpa", PTR), OK);
    static const uint8_t is[] = "\xc0\x0c\0\x0c\0\1\0\0\0\x3c\0\x11\5Dev-1\4home\4arpa";
    CHECK(got == len + sizeof(is) && !memcmp(out + len, is, sizeof(is)));
    CHECK_EQ(ask("10.4.168.192.in-addr.arpa", A), OK);
    CHECK_EQ(got, len);
    CHECK(ask("1.4.168.192.in-addr.arpa", PTR) == OK && got > len);
    CHECK(ask("12.4.168.192.in-addr.arpa", PTR) == OK && got == len + 12 + 44);
    CHECK_EQ(ask("11.4.168.192.in-addr.arpa", PTR), NXDOMAIN);          // no name
    CHECK_EQ(ask("99.4.168.192.in-addr.arpa", PTR), NXDOMAIN);
    static const char *const other[] = {"10.5.168.192.in-addr.arpa", "4.168.192.in-addr.arpa", "in-addr.arpa",
        "010.4.168.192.in-addr.arpa", "1.10.4.168.192.in-addr.arpa", "256.4.168.192.in-addr.arpa", "a.4.168.192.in-addr.arpa"};
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++)
        CHECK_EQ(ask(other[i], PTR), REFUSED);
}

TEST(what_is_no_question) {
    network();
    question("dev-1", A);
    for (size_t n = 0; n < len; n++) {
        got = dnsd_answer(&d, now, m, n, out);
        CHECK(n < 12 ? got == 0 : got == 12 && (out[3] & 15) == FORMERR);
    }
    m[2] |= 0x80;
    CHECK_EQ(dnsd_answer(&d, now, m, len, out), 0);     // an answer
    m[2] = 5 << 3;
    CHECK(dnsd_answer(&d, now, m, len, out) == 12 && (out[3] & 15) == NOTIMP);
    question("dev-1", A);
    m[5] = 2;
    CHECK(dnsd_answer(&d, now, m, len, out) == 12 && (out[3] & 15) == FORMERR);
    question("dev-1", A);
    m[12] = 0xc0;                                       // a pointer
    CHECK(dnsd_answer(&d, now, m, len, out) == 12 && (out[3] & 15) == FORMERR);
    question("dev-1", A);
    m[len - 1] = 3;                                     // CHAOS
    CHECK(dnsd_answer(&d, now, m, len, out) == len && (out[3] & 15) == REFUSED);
    question("dev-1", A);
    m[11] = 1;                                          // EDNS, in 11 bytes that follow: not looked at
    CHECK(dnsd_answer(&d, now, m, len + 11, out) == len + 16 && out[11] == 0);
}

TEST(the_longest_name) {
    network();
    memset(m, 0, sizeof(m));
    m[5] = 1;
    len = 12;
    for (unsigned i = 0; i < 4; i++) {
        uint8_t n = i < 3 ? 63 : 61;                    // 255 bytes with the end
        m[len++] = n;
        memset(m + len, 'a', n);
        len += n;
    }
    m[len++] = 0;
    m[len + 1] = A, m[len + 3] = 1, len += 4;
    CHECK(dnsd_answer(&d, now, m, len, out) == len && (out[3] & 15) == REFUSED);
    memmove(m + 13 + 63 + 1, m + 13 + 63, len - 76);    // one byte more
    m[12 + 64 * 3 + 1] = 62;
    m[12 + 63 + 1] = 63;
    CHECK(dnsd_answer(&d, now, m, len + 1, out) == 12);
}

TEST_MAIN(RUN(names); RUN(names_it_does_not_have); RUN(a_byte_that_no_name_has); RUN(from_address_to_name); RUN(another_domain);
          RUN(what_is_no_question); RUN(the_longest_name);)
