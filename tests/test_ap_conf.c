// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/ap_conf.c: the settings of the board's own Wi-Fi network, their defaults and their bounds.

#include "test.h"

#include <string.h>

#include "net/ap_conf.h"

static settings_network_t net;

TEST(defaults) {
    memset(&net, 0, sizeof(net));
    char name[AP_NAME_MAX + 1];
    uint32_t address;
    uint8_t prefix;
    ap_conf_name(&net, "kitchen", name);
    CHECK(!strcmp(name, "sos-kitchen"));
    ap_conf_name(&net, "a-hostname-of-more-than-32-characters", name);
    CHECK(!strcmp(name, "sos-a-hostname-of-more-than-32-c") && strlen(name) == AP_NAME_MAX);
    CHECK_EQ(ap_conf_channel(&net, ""), 0);         // the board chooses
    CHECK_EQ(ap_conf_security(&net), AP_WPA2);
    CHECK(AP_WPA2 == 1 && AP_WPA3 == 2 && AP_WPA3_WPA2 == 3);      // saved: they never change
    ap_conf_address(&net, &address, &prefix);
    CHECK(address == 0xc0a80401 && prefix == 24);
    memcpy(net.ap_addr, "\x08\x08\x08\x08", 4);     // nothing any command saves
    net.ap_prefix = 24;
    ap_conf_address(&net, &address, &prefix);
    CHECK(address == 0xc0a80401 && prefix == 24);
}

TEST(security) {
    memset(&net, 0, sizeof(net));
    CHECK(!ap_conf_set_security(&net, "wpa3") && ap_conf_security(&net) == AP_WPA3);
    CHECK(!ap_conf_set_security(&net, "wpa3-wpa2") && ap_conf_security(&net) == AP_WPA3_WPA2);
    static const char *const bad[] = {"", "wpa", "WPA3", "wpa2-wpa3", "wpa3 ", "open", "3"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(ap_conf_set_security(&net, bad[i]));
    CHECK_EQ(net.ap_security, AP_WPA3_WPA2);        // a refused one changes nothing
    CHECK(!ap_conf_set_security(&net, "wpa2") && net.ap_security == AP_WPA2);      // chosen, not the default
    CHECK(!ap_conf_set_security(&net, "default") && net.ap_security == 0);
    CHECK(!strcmp(ap_conf_security_name(AP_WPA3), "WPA3"));
    CHECK(!strcmp(ap_conf_security_name(AP_WPA3_WPA2), "WPA3 and WPA2"));
    CHECK(!ap_conf_security_name(0) && !ap_conf_security_name(4) && !ap_conf_security_name(255));
}

TEST(names) {
    memset(&net, 0, sizeof(net));
    char name[AP_NAME_MAX + 1];
    CHECK(!ap_conf_set_name(&net, "A longer name of this many bytes"));
    ap_conf_name(&net, "kitchen", name);
    CHECK(!strcmp(name, "A longer name of this many bytes"));
    CHECK(!ap_conf_set_name(&net, "Caf\xc3\xa9"));
    ap_conf_name(&net, "kitchen", name);
    CHECK(!strcmp(name, "Caf\xc3\xa9"));            // nothing of the one before
    CHECK(net.ap_name[6] == 0 && net.ap_name[20] == 0);
    CHECK(ap_conf_set_name(&net, "") && ap_conf_set_name(&net, "a\tb") && ap_conf_set_name(&net, "a\x7f"));
    CHECK(ap_conf_set_name(&net, "A longer name of these many bytes"));
    CHECK(!strcmp(net.ap_name, "Caf\xc3\xa9"));
    CHECK(!ap_conf_set_name(&net, "default") && !net.ap_name[0]);
}

TEST(channels) {
    memset(&net, 0, sizeof(net));
    CHECK(!ap_conf_set_channel(&net, "11", "") && ap_conf_channel(&net, "US") == 11);
    CHECK(ap_conf_set_channel(&net, "12", "") && ap_conf_set_channel(&net, "13", "US") && ap_conf_set_channel(&net, "12", "TW"));
    CHECK(!ap_conf_set_channel(&net, "13", "DE") && ap_conf_channel(&net, "DE") == 13);
    static const char *const bad[] = {"0", "14", "-1", "1 ", "", "01", "six", "1.5", "Auto", "auto "};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(ap_conf_set_channel(&net, bad[i], "DE"));
    CHECK_EQ(ap_conf_channel(&net, "DE"), 13);
    CHECK(ap_conf_channel(&net, "US") == 6 && ap_conf_channel(&net, "") == 6);     // the country changed
    CHECK(!ap_conf_set_channel(&net, "default", "") && !net.ap_channel);
    CHECK(!ap_conf_set_channel(&net, "6", "") && net.ap_channel == 6);      // chosen, not the default
    CHECK(!ap_conf_set_channel(&net, "auto", "") && !net.ap_channel && !ap_conf_channel(&net, "US"));
}

TEST(addresses) {
    memset(&net, 0, sizeof(net));
    static const struct { const char *text; uint32_t address; uint8_t prefix; } good[] = {
        {"192.168.7.1/24", 0xc0a80701, 24}, {"10.1.2.254/24", 0x0a0102fe, 24},
        {"172.16.0.17/28", 0xac100011, 28}, {"192.168.4.30/27", 0xc0a8041e, 27}};
    static const char *const bad[] = {
        "192.168.7.1", "192.168.7.0/24", "192.168.7.255/24", "172.16.0.16/28", "172.16.0.31/28",
        "192.168.7.1/23", "192.168.7.1/29", "8.8.8.1/24", "169.254.1.1/24", "192.168.7/24",
        "192.168.7.1/", "/24", "192.168.7.1/24 ", "192.168.7.1/024", "192.168.7.256/24", "",
        "192.168.7.1/24/24", "1111111111111111111111.1/24"};
    uint32_t address;
    uint8_t prefix;
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        CHECK(!ap_conf_set_address(&net, good[i].text));
        ap_conf_address(&net, &address, &prefix);
        CHECK(address == good[i].address && prefix == good[i].prefix);
    }
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (!ap_conf_set_address(&net, bad[i]))
            printf("taken: %s\n", bad[i]);
        CHECK(ap_conf_set_address(&net, bad[i]));
    }
    ap_conf_address(&net, &address, &prefix);
    CHECK(address == 0xc0a8041e && prefix == 27);
    CHECK(!ap_conf_set_address(&net, "default") && !net.ap_prefix && !net.ap_addr[0]);
}

TEST(passwords) {
    uint8_t random[AP_PASSWORD_LEN];
    char out[AP_PASSWORD_LEN + 1];
    bool seen[256] = {false};
    unsigned kinds = 0;
    for (unsigned from = 0; from < 256; from += AP_PASSWORD_LEN) {
        for (unsigned i = 0; i < AP_PASSWORD_LEN; i++)
            random[i] = (uint8_t)(from + i);
        ap_conf_password(random, out);
        CHECK_EQ(strlen(out), AP_PASSWORD_LEN);
        for (unsigned i = 0; i < AP_PASSWORD_LEN; i++) {
            CHECK(!strchr("lo01", out[i]));
            kinds += !seen[(uint8_t)out[i]];
            seen[(uint8_t)out[i]] = true;
        }
    }
    CHECK_EQ(kinds, 32);
}

TEST(rules) {
    fw_set_t s = {0};
    char text[FW_RULE_TEXT];
    CHECK(!fw_rule_parse(&s.rule[s.rules++], "drop ssh on ap"));
    CHECK(ap_conf_rules(&s) && s.rules == 4);
    static const char *const want[] = {"allow ssh from any on ap", "allow dns from any on ap",
                                       "allow dhcp from any on ap", "drop ssh from any on ap"};
    for (unsigned i = 0; i < 4; i++) {
        fw_rule_text(&s.rule[i], text);
        CHECK(!strcmp(text, want[i]));
    }
    CHECK(ap_conf_rules(&s) && s.rules == 4);       // they are there
    s.rules = 1;                                    // one is, and two fit
    while (s.rules < FW_RULES - 2)
        CHECK(!fw_rule_parse(&s.rule[s.rules++], "allow http"));
    CHECK(ap_conf_rules(&s) && s.rules == FW_RULES);
    fw_rule_text(&s.rule[0], text);
    CHECK(!strcmp(text, want[1]));
    s.rules = FW_RULES;
    s.rule[0].what = FW_HTTP;                       // no room for the one that is gone
    fw_set_t was = s;
    CHECK(!ap_conf_rules(&s) && !memcmp(&s, &was, sizeof(s)));
}

TEST(overlaps) {
    CHECK(ap_conf_overlaps(0xc0a80401, 24, 0xc0a80416, 24));
    CHECK(ap_conf_overlaps(0xc0a80401, 24, 0xc0a80001, 16) && ap_conf_overlaps(0xc0a80001, 16, 0xc0a80401, 24));
    CHECK(!ap_conf_overlaps(0xc0a80401, 24, 0xc0a80501, 24));
    CHECK(!ap_conf_overlaps(0xc0a80401, 28, 0xc0a80411, 28));
}

#define A1 0xc0a80401u
#define A2 0xac160401u
#define A3 0x0ad60401u

static uint32_t place(const ap_joined_t *joined) {      // 0: none
    uint32_t a = 0;
    uint8_t prefix = 0;
    const char *why = ap_conf_place(&net, joined, &a, &prefix);
    CHECK(a && prefix >= AP_PREFIX_MIN && prefix <= AP_PREFIX_MAX);    // `wifi ap` shows it either way
    return why ? 0 : a;
}

static void tunnel(uint32_t a, uint8_t prefix) {
    const uint8_t b[4] = {(uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a};
    memcpy(net.wg_addr, b, 4);
    net.wg_prefix = prefix;
}

static void route(unsigned i, uint32_t to, uint8_t prefix, uint8_t how) {
    const uint8_t r[10] = {(uint8_t)(to >> 24), (uint8_t)(to >> 16), (uint8_t)(to >> 8), (uint8_t)to, prefix, how};
    memcpy(net.route[i], r, sizeof(r));
    if (net.routes <= i)
        net.routes = (uint8_t)(i + 1);
}

TEST(place_by_default) {
    memset(&net, 0, sizeof(net));
    CHECK_EQ(place(NULL), A1);
    CHECK_EQ(place(&(ap_joined_t){0}), A1);
    // One network, however wide, takes one of the three. With a second one the last is left.
    static const uint32_t in[] = {A1, A2, A3};
    static const unsigned widest[] = {16, 12, 8};
    for (unsigned k = 0; k < 3; k++) {
        for (unsigned prefix = widest[k]; prefix <= 30; prefix++) {
            for (int far = 0; far < 2; far++) {         // the same subnet, or the one beside it
                uint32_t a = far ? in[k] ^ 1u << (32 - prefix) : in[k] + 1;
                bool hit = !far || prefix > 24;         // in one /24 with it all the same
                uint32_t want = hit && k == 0 ? A2 : A1;
                CHECK_EQ(place(&(ap_joined_t){.address = a, .prefix = (uint8_t)prefix}), want);
                tunnel(a, (uint8_t)prefix);
                CHECK_EQ(place(NULL), want);
                uint32_t two = place(&(ap_joined_t){.address = A1 + 1, .prefix = 24});
                CHECK_EQ(two, hit && k == 1 ? A3 : A2);
                tunnel(0, 0);
            }
        }
    }
    tunnel(A1 + 5, 32);                                 // a tunnel of one address
    CHECK_EQ(place(NULL), A2);
}

TEST(place_beside_routes) {
    memset(&net, 0, sizeof(net));
    route(0, 0, 0, NET_ROUTE_WG);                       // everything, in one or in two halves
    route(1, 0x80000000u, 1, NET_ROUTE_WG);
    route(2, 0xc0a80000u, 16, NET_ROUTE_UNREACHABLE);
    CHECK_EQ(place(NULL), A1);
    route(3, 0xc0a80000u, 16, NET_ROUTE_WIFI);
    CHECK_EQ(place(NULL), A2);
    route(4, A2 + 7, 32, NET_ROUTE_WG);                 // one host in it
    CHECK_EQ(place(NULL), A3);
    route(5, 0x0a000000u, 8, NET_ROUTE_WG);
    CHECK_EQ(place(NULL), 0);

    memset(&net, 0, sizeof(net));
    memcpy(net.wg_allowed[0], "\0\0\0\0\0", 5);
    memcpy(net.wg_allowed[1], "\xc0\xa8\0\0\x10", 5);
    memcpy(net.wg_allowed[2], "\x80\0\0\0\x01", 5);
    net.wg_allowed_count = 3;
    CHECK_EQ(place(NULL), A1);                          // there is no tunnel
    tunnel(0x0a090001u, 24);
    CHECK_EQ(place(NULL), A2);
    net.wg_allowed[1][4] = 1;                           // half of everything
    CHECK_EQ(place(NULL), A1);
    net.wg_allowed[1][4] = 16;
    memcpy(net.wg_dns[0], "\xac\x16\x04\x35", 4);
    net.wg_dns_count = 1;
    CHECK_EQ(place(NULL), A3);
}

TEST(place_beside_dns_servers) {
    memset(&net, 0, sizeof(net));
    ap_joined_t lan = {.address = 0x0a000005u, .prefix = 24, .dns = {0x01010101u, A1 + 52}};
    CHECK_EQ(place(&lan), A2);
    lan.dns[1] = A1 + 256;
    CHECK_EQ(place(&lan), A1);
}

TEST(place_that_root_set) {
    memset(&net, 0, sizeof(net));
    CHECK(!ap_conf_set_address(&net, "192.168.7.1/26"));
    CHECK_EQ(place(NULL), 0xc0a80701u);
    route(0, 0xc0a80000u, 16, NET_ROUTE_WG);            // root's word against root's
    ap_joined_t lan = {.address = 0xc0a80741u, .prefix = 26, .dns = {0xc0a80702u}};
    CHECK_EQ(place(&lan), 0xc0a80701u);
    lan.prefix = 24;                                    // it doesn't move
    CHECK_EQ(place(&lan), 0);
    tunnel(0xc0a80020u, 16);
    CHECK_EQ(place(NULL), 0);
    CHECK(!ap_conf_set_address(&net, "192.168.4.1/24"));    // set, though it is the default's too
    CHECK_EQ(place(NULL), 0);
    CHECK(!ap_conf_set_address(&net, "default"));
    CHECK_EQ(place(NULL), A2);
}

// While it runs: with the address it has, whatever is saved for the next start.
TEST(clash_while_it_runs) {
    memset(&net, 0, sizeof(net));
    ap_joined_t lan = {.address = A1 + 1, .prefix = 24};
    CHECK(!ap_conf_clash(&net, NULL, A1, 24, false) && !ap_conf_clash(&net, &(ap_joined_t){0}, A1, 24, false));
    CHECK(ap_conf_clash(&net, &lan, A1, 24, false) && ap_conf_clash(&net, &lan, A1, 24, true));
    CHECK(!ap_conf_clash(&net, &lan, A2, 24, false));
    CHECK(!ap_conf_set_address(&net, "192.168.4.1/24"));
    CHECK(!ap_conf_clash(&net, &lan, A2, 24, false));
    lan = (ap_joined_t){.address = 0x0a000005u, .prefix = 24, .dns = {A1 + 52}};
    CHECK(ap_conf_clash(&net, &lan, A1, 24, false) && !ap_conf_clash(&net, &lan, A1, 24, true));
    route(0, A2, 24, NET_ROUTE_WIFI);
    CHECK(ap_conf_clash(&net, NULL, A2, 24, false) && !ap_conf_clash(&net, NULL, A2, 24, true));
    tunnel(A2 + 9, 32);
    CHECK(ap_conf_clash(&net, NULL, A2, 24, true));
    // What it takes for the next start has no clash: it isn't stopped as soon as it is up.
    CHECK(!ap_conf_set_address(&net, "default"));
    uint32_t a = place(&lan);
    CHECK(a == A3 && !ap_conf_clash(&net, &lan, a, 24, false));
}

TEST(join) {
    memset(&net, 0, sizeof(net));
    CHECK(!ap_conf_set_join(&net, "on") && net.ap_join == 1);
    CHECK(ap_conf_set_join(&net, "yes") && ap_conf_set_join(&net, "") && ap_conf_set_join(&net, "on ") && net.ap_join == 1);
    CHECK(!ap_conf_set_join(&net, "off") && !net.ap_join);
    CHECK(!ap_conf_set_join(&net, "on") && !ap_conf_set_join(&net, "default") && !net.ap_join);
}

TEST(forward) {
    memset(&net, 0, sizeof(net));
    CHECK(ap_conf_set_forward(&net, "on") && !net.ap_forward);      // the address is every board's
    net.ap_forward = 1;                                             // saved by something else
    CHECK(!ap_conf_forward(&net));
    net.ap_forward = 0;
    CHECK(!ap_conf_set_address(&net, "192.168.7.1/24") && !ap_conf_forward(&net));
    CHECK(ap_conf_set_forward(&net, "yes") && !net.ap_forward);
    CHECK(!ap_conf_set_forward(&net, "on") && ap_conf_forward(&net));
    CHECK(ap_conf_set_address(&net, "default") && ap_conf_forward(&net));
    CHECK(!ap_conf_set_address(&net, "192.168.8.1/24") && ap_conf_forward(&net));
    static const char *const taken[] = {"192.168.4.1/24", "192.168.4.65/26", "172.22.4.9/24", "10.214.4.1/28"};
    for (unsigned i = 0; i < 4; i++) {              // some board's default, typed in
        settings_network_t n = {0};
        CHECK(ap_conf_set_address(&net, taken[i]) && ap_conf_forward(&net));
        CHECK(!ap_conf_set_address(&n, taken[i]) && ap_conf_set_forward(&n, "on") && !n.ap_forward);
    }
    CHECK(!ap_conf_set_forward(&net, "off") && !ap_conf_forward(&net) && !ap_conf_set_address(&net, "default"));
}

TEST(domain) {
    static const char *const good[] = {"lan", "Home", "internal", "bench.lan", "lab.example.org", "home.arpa",
        "board1.HOME.arpa", "a-b.c1.2.x9", "my.lan1", "a2345678.b2345678.c2345678.lan"};
    static const char *const bad[] = {"", ".", "a.", ".lan", "a..lan", "-a.lan", "a-.lan", "a.-lan", "a.lan-", "a_b.lan",
        "a b.lan", "a.lan ", "caf\xc3\xa9.lan", "a\x01.lan", "a2345678.b2345678.c23456789.lan", "com", "bench", "arpa",
        "local", "bench.local", "LOCAL", "x.localhost", "x.onion", "in-addr.arpa", "168.192.in-addr.arpa",
        "xhome.arpa", "x.arpa", "192.168.4.1", "a.1", "7"};
    memset(&net, 0, sizeof(net));
    CHECK(!strcmp(ap_conf_domain(&net), "home.arpa"));
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        CHECK(!ap_conf_set_domain(&net, good[i]) && !strcmp(ap_conf_domain(&net), good[i]));
    CHECK(!ap_conf_set_domain(&net, "lan") && net.ap_domain[4] == 0 && net.ap_domain[20] == 0);
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(ap_conf_set_domain(&net, bad[i]) && !strcmp(net.ap_domain, "lan"));
        if (bad[i][0] && strlen(bad[i]) <= NET_DOMAIN_MAX) {        // saved by something else
            settings_network_t other = {0};
            strcpy(other.ap_domain, bad[i]);
            CHECK(!strcmp(ap_conf_domain(&other), "home.arpa"));
        }
    }
    CHECK(!ap_conf_set_domain(&net, "default") && !net.ap_domain[0]);
}

TEST_MAIN(RUN(domain); RUN(forward); RUN(clash_while_it_runs); RUN(join); RUN(place_by_default); RUN(place_beside_routes); RUN(place_beside_dns_servers); RUN(place_that_root_set);
          RUN(defaults); RUN(security); RUN(names); RUN(channels); RUN(addresses); RUN(passwords); RUN(rules); RUN(overlaps);)
