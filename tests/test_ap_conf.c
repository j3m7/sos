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
    CHECK_EQ(ap_conf_channel(&net, ""), 6);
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
    static const char *const bad[] = {"0", "14", "-1", "1 ", "", "01", "six", "1.5"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(ap_conf_set_channel(&net, bad[i], "DE"));
    CHECK_EQ(ap_conf_channel(&net, "DE"), 13);
    CHECK(ap_conf_channel(&net, "US") == 6 && ap_conf_channel(&net, "") == 6);     // the country changed
    CHECK(!ap_conf_set_channel(&net, "default", "") && !net.ap_channel);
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

TEST_MAIN(RUN(defaults); RUN(security); RUN(names); RUN(channels); RUN(addresses); RUN(passwords); RUN(rules); RUN(overlaps);)
