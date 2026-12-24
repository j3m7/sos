// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg_conf.c: the tunnel's settings in the feature record, and as typed.

#include "test.h"

#include "core/featrec.h"
#include "net/wg_conf.h"

// A key pair of `wg genkey | wg pubkey`'s form: bytes 0..31.
#define KEY_TEXT "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="

static wg_conf_t full(void) {
    wg_conf_t c = {.have_priv = true, .have_peer = true, .have_psk = true, .on = true,
                   .host = "vpn.example.org", .port = 51821, .addr = {10, 99, 0, 2}, .prefix = 24,
                   .keepalive_s = 300};
    memset(c.priv, 1, 32);
    memset(c.peer_pub, 2, 32);
    memset(c.psk, 3, 32);
    return c;
}

TEST(round_trip) {
    uint8_t list[512];
    size_t len = 0;
    wg_conf_t c = full(), got;
    CHECK(featrec_put(list, &len, sizeof(list), 900, "other", 5));      // another feature's
    CHECK(wg_conf_put(list, &len, sizeof(list), &c));
    wg_conf_get(list, len, &got);
    CHECK_MEM(&got, &c, sizeof(c));
    CHECK(wg_conf_complete(&got));
    c.have_psk = c.on = false;                  // taken out again, not left behind
    CHECK(wg_conf_put(list, &len, sizeof(list), &c));
    wg_conf_get(list, len, &got);
    CHECK(!got.have_psk && !got.on);
    CHECK_EQ(got.psk[0], 0);
    size_t n;
    const uint8_t *v = featrec_get(list, len, 900, &n);
    CHECK(v && n == 5 && !memcmp(v, "other", 5));
    CHECK(!wg_conf_put(list, &len, len, &(wg_conf_t){.have_psk = true}) || len <= sizeof(list));
}

TEST(bad_fields_count_as_missing) {
    uint8_t list[512] = {0};
    size_t len = 0;
    wg_conf_t c = full(), got;
    wg_conf_get(list, 0, &got);
    CHECK(!wg_conf_complete(&got));
    CHECK(wg_conf_put(list, &len, sizeof(list), &c));
    size_t was = len;
    CHECK(featrec_put(list, &len, sizeof(list), 1, "short", 5));
    wg_conf_get(list, len, &got);
    CHECK(!got.have_priv && got.have_peer);
    len = was = 0;
    CHECK(wg_conf_put(list, &len, sizeof(list), &c));
    CHECK(featrec_put(list, &len, sizeof(list), 4, "a b", 3));
    CHECK(featrec_put(list, &len, sizeof(list), 7, "\x21", 1));         // a prefix of 33
    wg_conf_get(list, len, &got);
    CHECK(!got.host[0] && !got.prefix && !wg_conf_complete(&got));
}

TEST(keys) {
    uint8_t k[32], want[32];
    char text[WG_CONF_KEY_TEXT];
    for (unsigned i = 0; i < 32; i++)
        want[i] = (uint8_t)i;
    CHECK(!wg_conf_parse_key(KEY_TEXT, k));
    CHECK_MEM(k, want, 32);
    wg_conf_key_text(k, text);
    CHECK(!strcmp(text, KEY_TEXT));
    memset(want, 0xff, 32);
    wg_conf_key_text(want, text);
    CHECK(!strcmp(text, "//////////////////////////////////////////8="));
    CHECK(!wg_conf_parse_key(text, k));
    CHECK_MEM(k, want, 32);
    CHECK(wg_conf_parse_key("", k));
    CHECK(wg_conf_parse_key("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8", k));
    CHECK(wg_conf_parse_key("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8==", k));
    CHECK(wg_conf_parse_key("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHg==", k));   // 31 bytes
    CHECK(wg_conf_parse_key("AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8A", k));   // 33
    CHECK(wg_conf_parse_key("AAECAwQFBgcICQoL A0ODxAREhMUFRYXGBkaGxwdHh8=", k));
    CHECK_MEM(k, want, 32);                     // a bad one changes nothing
}

TEST(endpoints) {
    wg_conf_t c = {0};
    CHECK(!wg_conf_parse_endpoint("vpn.example.org", &c));
    CHECK(!strcmp(c.host, "vpn.example.org") && c.port == 51820);
    CHECK(!wg_conf_parse_endpoint("192.0.2.7:443", &c));
    CHECK(!strcmp(c.host, "192.0.2.7") && c.port == 443);
    static const char *const bad[] = {"", ":51820", "a:", "a:0", "a:65536", "a:1x", "a b", "a..b",
                                      "2001:db8::1", "a:-1"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(wg_conf_parse_endpoint(bad[i], &c));
    char longest[80];
    memset(longest, 'a', sizeof(longest));
    longest[64] = '\0';
    CHECK(wg_conf_parse_endpoint(longest, &c));
    longest[63] = '\0';
    CHECK(!wg_conf_parse_endpoint(longest, &c));
}

TEST(addresses) {
    wg_conf_t c = {0};
    CHECK(!wg_conf_parse_address("10.99.0.2/24", &c));
    CHECK_MEM(c.addr, "\x0a\x63\x00\x02", 4);
    CHECK_EQ(c.prefix, 24);
    static const char *const bad[] = {"", "10.99.0.2", "10.99.0.2/", "10.99.0.2/7", "10.99.0.2/31",
                                      "10.99.0.0/24", "10.99.0.255/24", "127.0.0.2/8", "/24",
                                      "224.0.0.1/24", "0.1.2.3/8", "10.99.0/24", "10.99.0.2/24 ",
                                      "1000.1000.1000.1000/24"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(wg_conf_parse_address(bad[i], &c));
    CHECK_EQ(c.prefix, 24);
    CHECK(!wg_conf_parse_address("10.99.0.255/16", &c));        // not that network's broadcast
}

TEST(keepalives) {
    wg_conf_t c = {.keepalive_s = 9};
    CHECK(wg_conf_parse_keepalive("", &c));
    CHECK(wg_conf_parse_keepalive("3601", &c));
    CHECK(wg_conf_parse_keepalive("25s", &c));
    CHECK_EQ(c.keepalive_s, 9);
    CHECK(!wg_conf_parse_keepalive("0", &c));
    CHECK_EQ(c.keepalive_s, 0);
}

TEST_MAIN(RUN(round_trip); RUN(bad_fields_count_as_missing); RUN(keys); RUN(endpoints);
          RUN(addresses); RUN(keepalives);)
