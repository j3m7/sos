// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg_conf.c: the tunnel's settings from the records, and as typed.

#include "test.h"

#include "net/wg_conf.h"

// A key pair of `wg genkey | wg pubkey`'s form: bytes 0..31.
#define KEY_TEXT "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="

static wg_conf_t full(void) {
    wg_conf_t c = {.have_priv = true, .have_peer = true, .have_psk = true, .on = true,
                   .host = "vpn.example.org", .port = 51821, .addr = {10, 99, 0, 2}, .prefix = 24,
                   .keepalive_s = 300, .allowed_count = 1, .allowed = {{10, 0, 0, 0, 8}},
                   .dns_count = 1, .dns = {{10, 99, 0, 1}}};
    memset(c.priv, 1, 32);
    memset(c.peer_pub, 2, 32);
    memset(c.psk, 3, 32);
    return c;
}

static settings_identity_t id;
static settings_network_t net;

TEST(round_trip) {
    wg_conf_t c = full(), got;
    memset(&net, 0, sizeof(net));
    net.routes = 1;                             // another feature's
    memcpy(id.wg_private, c.priv, 32);
    wg_conf_put(&c, &net);
    wg_conf_get(&id, &net, &got);
    CHECK_MEM(&got, &c, sizeof(c));
    CHECK(wg_conf_complete(&got));
    for (unsigned i = 0; i < 32; i++)
        CHECK_EQ(net.wg_imported[i], 0);        // the board's own key isn't here
    c.have_psk = c.on = false;                  // taken out again, not left behind
    strcpy(c.host, "b");
    wg_conf_put(&c, &net);
    wg_conf_get(&id, &net, &got);
    CHECK(!got.have_psk && !got.on && !strcmp(got.host, "b"));
    CHECK_EQ(got.psk[0], 0);
    CHECK_EQ(net.wg_host[2], 0);
    CHECK_EQ(net.routes, 1);
}

TEST(an_imported_key) {
    wg_conf_t c = full(), got;
    memset(&net, 0, sizeof(net));
    memset(id.wg_private, 9, 32);
    c.imported = true;
    wg_conf_put(&c, &net);
    wg_conf_get(&id, &net, &got);
    CHECK_MEM(&got, &c, sizeof(c));             // before the board's own
    c.imported = false;
    wg_conf_put(&c, &net);
    wg_conf_get(&id, &net, &got);
    CHECK(got.have_priv && !got.imported && got.priv[0] == 9);
}

TEST(what_cannot_be_used_counts_as_missing) {
    wg_conf_t c = full(), got;
    memset(&net, 0, sizeof(net));
    memset(&id, 0, sizeof(id));
    wg_conf_get(&id, &net, &got);
    CHECK(!wg_conf_complete(&got));
    wg_conf_put(&c, &net);
    wg_conf_get(&id, &net, &got);
    CHECK(!got.have_priv && got.have_peer);
    strcpy(net.wg_host, "a b");
    net.wg_prefix = 31;
    wg_conf_get(&id, &net, &got);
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
    CHECK(!wg_conf_parse_address("10.5.0.0/32", &c));           // alone: no network around it
    CHECK_EQ(c.prefix, 32);
}

TEST(networks) {
    char text[WG_CONF_LIST];
    wg_conf_t c = {0};
    CHECK(!wg_conf_parse_networks("10.0.0.0/8, 172.16.5.5/12 1.2.3.4", &c));
    CHECK_EQ(c.allowed_count, 3);
    CHECK_MEM(c.allowed[1], "\xac\x10\x00\x00\x0c", 5);
    CHECK(!strcmp(wg_conf_networks_text(&c, text), "10.0.0.0/8, 172.16.0.0/12, 1.2.3.4"));
    static const char *const bad[] = {"10.0.0.0/33", "x", "10.0.0.0/8,::/0", "1.1.1.1 2.2.2.2 3.3.3.3 4.4.4.4 5.5.5.5",
                                      "1.1.1.1 2.2.2.2 3.3.3.3 4.4.4.4 5.5.5.5 6.6.6.6",
                                      "255.255.255.255/255.255.255.255/255.255.255.255"};
    for (unsigned i = 0; i < 6; i++)
        CHECK(wg_conf_parse_networks(bad[i], &c));
    CHECK_EQ(c.allowed_count, 3);
    CHECK(!wg_conf_parse_networks("128.0.0.0/1,1.1.1.1,2.2.2.2,3.3.3.3,0.0.0.0/1", &c));
    CHECK(!strcmp(wg_conf_networks_text(&c, text), "1.1.1.1, 2.2.2.2, 3.3.3.3, 0.0.0.0/0"));
    CHECK(!wg_conf_parse_networks("111.111.111.111/31,122.122.122.122/31,133.133.133.133/31,144.144.144.144/31", &c));
    CHECK_EQ(strlen(wg_conf_networks_text(&c, text)), 4 * 18 + 6);
    CHECK(!wg_conf_parse_networks("-", &c));
    CHECK(!c.allowed_count && !c.allowed[0][0]);
}

TEST(dns) {
    char text[WG_CONF_LIST];
    wg_conf_t c = {0};
    CHECK(!wg_conf_parse_dns("10.64.0.1, 1.1.1.1", &c));
    CHECK(!strcmp(wg_conf_dns_text(&c, text), "10.64.0.1, 1.1.1.1"));
    CHECK(wg_conf_parse_dns("1.1.1.1 2.2.2.2 3.3.3.3", &c));
    CHECK(wg_conf_parse_dns("dns.example", &c));
    CHECK(wg_conf_parse_dns("224.0.0.1", &c));
    CHECK_EQ(c.dns_count, 2);
    CHECK(!wg_conf_parse_dns("-", &c));
    CHECK(!c.dns_count && !c.dns[0][0]);
}

// What may come from the peer, and a policy that is there because root chose it.
TEST(what_the_record_allows) {
    wg_conf_t c = full();
    memset(&net, 0, sizeof(net));
    CHECK(!net_wg_allows(&net, 0, 0));
    wg_conf_put(&c, &net);
    CHECK(net_wg_allows(&net, 0x0a630000, 24) && net_wg_allows(&net, 0x0a000000, 8));
    CHECK(net_wg_allows(&net, 0x0a010203, 32));
    const uint8_t own[4] = {10, 99, 0, 2};
    CHECK(net_inside(0x0a630000, 24, own, 16) && !net_inside(0x0a630000, 8, own, 16));
    CHECK(!net_inside(0x0a640000, 24, own, 16) && !net_inside(0x0a630000, 24, own, 0));
    CHECK(!net_wg_allows(&net, 0x0a000000, 7) && !net_wg_allows(&net, 0x0b000000, 8));
    CHECK(!net_wg_allows(&net, 0, 0));
    CHECK(!wg_conf_parse_networks("0.0.0.0/0", &c));
    wg_conf_put(&c, &net);
    CHECK(net_wg_allows(&net, 0, 0) && net_wg_allows(&net, 0x80000000, 1));
    CHECK(!net_policy_chosen(&net, FW_WG));
    net.policies = 1;
    net.policy[0][0] = FW_WG;
    CHECK(net_policy_chosen(&net, FW_WG) && !net_policy_chosen(&net, FW_WIFI));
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

TEST_MAIN(RUN(round_trip); RUN(an_imported_key); RUN(what_cannot_be_used_counts_as_missing); RUN(keys); RUN(endpoints);
          RUN(addresses); RUN(networks); RUN(dns); RUN(what_the_record_allows); RUN(keepalives);)
