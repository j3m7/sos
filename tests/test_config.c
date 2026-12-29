// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/config.c: checks of what is typed, key parsing, and the lists of keys,
// users, groups and networks.

#include <stdint.h>

#include "core/config.h"
#include "core/config_priv.h"
#include "test.h"

// Public keys generated with ssh-keygen for these tests (no private parts anywhere).
#define ED25519_LINE "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x alice@laptop"
#define ECDSA_LINE   "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= bob@desk"
#define RSA_LINE     "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQDV rsa@x"

static bool all_zero(const void *p, size_t len) {
    const uint8_t *b = p;
    for (size_t i = 0; i < len; i++)
        if (b[i])
            return false;
    return true;
}

// Add a key listed for root alone: what most of these tests need a trusted key to be.
static const char *key_add_root(sos_config_t *c, config_key_t *k) {
    k->uid_count = 1;
    k->uids[0] = CONFIG_UID_ROOT;
    return config_key_add(c, k);
}

static void sample(sos_config_t *c, const char *ssid) {
    config_defaults(c);
    strcpy(c->wifi[0].ssid, ssid);
    strcpy(c->wifi[0].password, "correct horse");
    strcpy(c->hostname, "pico");
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    CHECK(key_add_root(c, &k) == NULL);
}

// --- validation ----------------------------------------------------------------------------------

// #610: static resolvers and a static address.
TEST(ipv4_parse) {
    uint8_t a[4];
    CHECK(config_parse_ipv4("192.168.1.5", a) && a[0] == 192 && a[1] == 168 && a[2] == 1 &&
          a[3] == 5);
    CHECK(config_parse_ipv4("0.0.0.0", a));
    CHECK(config_parse_ipv4("255.255.255.255", a) && a[3] == 255);
    CHECK(!config_parse_ipv4("256.1.1.1", a));
    CHECK(!config_parse_ipv4("1.2.3", a));
    CHECK(!config_parse_ipv4("1.2.3.4.5", a));
    CHECK(!config_parse_ipv4("1.2.3.4 ", a));
    CHECK(!config_parse_ipv4("1..2.3", a));
    CHECK(!config_parse_ipv4("01234.1.1.1", a));
    CHECK(!config_parse_ipv4("a.b.c.d", a));
    CHECK(!config_parse_ipv4("", a));
}

TEST(dns_servers_checked) {
    uint8_t s[CONFIG_DNS_SERVERS][4] = {{0}};
    CHECK(config_check_dns_servers(s) == NULL);                 // none: DHCP's
    memcpy(s[0], (uint8_t[]){9, 9, 9, 9}, 4);
    CHECK(config_check_dns_servers(s) == NULL);
    memcpy(s[1], (uint8_t[]){149, 112, 112, 112}, 4);
    CHECK(config_check_dns_servers(s) == NULL);
    memset(s[0], 0, 4);
    CHECK(config_check_dns_servers(s) != NULL);                 // second without the first
    memcpy(s[0], (uint8_t[]){127, 0, 0, 1}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
    memcpy(s[0], (uint8_t[]){224, 0, 0, 251}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
    memcpy(s[0], (uint8_t[]){0, 1, 2, 3}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
}

TEST(static_ip_checked) {
    const uint8_t zero[4] = {0}, a[4] = {192, 168, 1, 50}, gw[4] = {192, 168, 1, 1};
    CHECK(config_check_static_ip(zero, 0, zero) == NULL);       // DHCP
    CHECK(config_check_static_ip(a, 24, gw) == NULL);
    CHECK(config_check_static_ip(a, 0, gw) != NULL);            // half-set
    CHECK(config_check_static_ip(a, 7, gw) != NULL);
    CHECK(config_check_static_ip(a, 31, gw) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){192, 168, 1, 0}, 24, gw) != NULL);    // network
    CHECK(config_check_static_ip((uint8_t[]){192, 168, 1, 255}, 24, gw) != NULL);  // broadcast
    CHECK(config_check_static_ip(a, 24, (uint8_t[]){192, 168, 2, 1}) != NULL);    // outside
    CHECK(config_check_static_ip(a, 24, a) != NULL);                               // itself
    CHECK(config_check_static_ip(a, 24, zero) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){127, 0, 0, 5}, 8, (uint8_t[]){127, 0, 0, 1}) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){10, 1, 2, 3}, 8, (uint8_t[]){10, 0, 0, 1}) == NULL);
}

TEST(wifi_country_checked) {
    CHECK(config_check_country("") == NULL);
    CHECK(config_check_country("US") == NULL);
    CHECK(config_check_country("us") != NULL);
    CHECK(config_check_country("U") != NULL);
    CHECK(config_check_country("USA") != NULL);
}

TEST(wifi_retries_parsed) {
    sos_config_t c = {0};
    CHECK_EQ(config_wifi_retries(&c), CONFIG_WIFI_RETRIES_DEFAULT);     // not set
    uint8_t v = 99;
    CHECK(config_parse_wifi_retries("1", &v) && v == 1);
    CHECK(config_parse_wifi_retries("32", &v) && v == 32);
    CHECK(config_parse_wifi_retries("015", &v) && v == 15);
    c.wifi_retries = v;
    CHECK_EQ(config_wifi_retries(&c), 15);          // set to what the default is: still set
    CHECK(config_parse_wifi_retries("default", &v) && v == 0);
    c.wifi_retries = v;
    CHECK_EQ(config_wifi_retries(&c), CONFIG_WIFI_RETRIES_DEFAULT);
    v = 7;
    static const char *const bad[] = {"0", "33", "255", "256", "1000", "", " 5", "5 ", "+5", "-1",
                                      "5x", "0x5", "Default", "default "};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!config_parse_wifi_retries(bad[i], &v) && v == 7);
}

TEST(mac_parsed_and_checked) {
    static const uint8_t want[CONFIG_MAC_LEN] = {0x02, 0x00, 0x5e, 0x1a, 0xbc, 0xff};
    static const char *const good[] = {"02:00:5e:1a:bc:ff", "02-00-5E-1A-BC-FF", "02:00:5E:1a:Bc:fF"};
    uint8_t v[CONFIG_MAC_LEN];
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        memset(v, 0, sizeof(v));
        CHECK(config_parse_mac(good[i], v) && !memcmp(v, want, sizeof(v)));
    }
    static const char *const bad[] = {"", "02", "02:00:5e:1a:bc", "02:00:5e:1a:bc:", "02:00:5e:1a:bc:f",
                                      "02:00:5e:1a:bc:ff:", "02:00:5e:1a:bc:ff:00", "02:00:5e:1a:bc:fg",
                                      "02:00-5e:1a:bc:ff", "02005e1abcff", "2:0:5e:1a:bc:ff",
                                      " 02:00:5e:1a:bc:ff", "02:00:5e:1a:bc:ff ", "02.00.5e.1a.bc.ff"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!config_parse_mac(bad[i], v) && !memcmp(v, want, sizeof(v)));
    CHECK(config_check_mac(want) == NULL);
    CHECK(config_check_mac((const uint8_t[]){0x28, 0xcd, 0xc1, 0, 0, 1}) == NULL);  // a maker's
    CHECK(config_check_mac((const uint8_t[]){0, 0, 0, 0, 0, 1}) == NULL);
    CHECK(config_check_mac((const uint8_t[]){0, 0, 0, 0, 0, 0}) != NULL);
    CHECK(config_check_mac((const uint8_t[]){0x01, 0, 0x5e, 0, 0, 1}) != NULL);
    CHECK(config_check_mac((const uint8_t[]){0xff, 0xff, 0xff, 0xff, 0xff, 0xff}) != NULL);
}

TEST(ssid_rules) {
    CHECK(config_check_ssid("home") == NULL);
    CHECK(config_check_ssid("12345678901234567890123456789012") == NULL);    // 32
    CHECK(config_check_ssid("123456789012345678901234567890123") != NULL);   // 33
    CHECK(config_check_ssid("") != NULL);
}

TEST(password_rules) {
    CHECK(config_check_password("") == NULL);                  // open network
    CHECK(config_check_password("12345678") == NULL);
    CHECK(config_check_password("1234567") != NULL);           // too short for WPA2
    char p[65];
    memset(p, 'p', 63); p[63] = '\0';
    CHECK(config_check_password(p) == NULL);
    p[63] = 'p'; p[64] = '\0';
    CHECK(config_check_password(p) != NULL);                   // 64
    CHECK(config_check_password("abcdefg\x01") != NULL);       // control character
}

TEST(hostname_rules) {
    CHECK(config_check_hostname("sos") == NULL);
    CHECK(config_check_hostname("pico-2w") == NULL);
    CHECK(config_check_hostname("-pico") != NULL);
    CHECK(config_check_hostname("pico-") != NULL);
    CHECK(config_check_hostname("pi co") != NULL);
    CHECK(config_check_hostname("pico.local") != NULL);
    CHECK(config_check_hostname("") != NULL);
}

TEST(ntp_server_rules) {
    CHECK(config_check_ntp_server("pool.ntp.org") == NULL);
    CHECK(config_check_ntp_server("time-a.example") == NULL);
    CHECK(config_check_ntp_server("192.168.1.1") == NULL);
    CHECK(config_check_ntp_server("ntp") == NULL);
    CHECK(config_check_ntp_server("") != NULL);
    CHECK(config_check_ntp_server(".pool.ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool.ntp.org.") != NULL);
    CHECK(config_check_ntp_server("pool..ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool.ntp.org:123") != NULL);
    char longest[CONFIG_NTP_SERVER_MAX + 2];
    memset(longest, 'a', CONFIG_NTP_SERVER_MAX);
    longest[CONFIG_NTP_SERVER_MAX] = '\0';
    CHECK(config_check_ntp_server(longest) == NULL);
    longest[CONFIG_NTP_SERVER_MAX] = 'a';
    longest[CONFIG_NTP_SERVER_MAX + 1] = '\0';
    CHECK(config_check_ntp_server(longest) != NULL);
}

TEST(console_password_checks) {
    CHECK(config_check_console_password("12345678") == NULL);
    CHECK(config_check_console_password("correct horse battery staple!") == NULL);
    CHECK(config_check_console_password("1234567") != NULL);                // too short
    CHECK(config_check_console_password("") != NULL);
    char longest[CONFIG_CONSOLE_PW_MAX + 2];
    memset(longest, 'a', sizeof(longest));
    longest[CONFIG_CONSOLE_PW_MAX] = '\0';
    CHECK(config_check_console_password(longest) == NULL);
    longest[CONFIG_CONSOLE_PW_MAX] = 'a';
    longest[CONFIG_CONSOLE_PW_MAX + 1] = '\0';
    CHECK(config_check_console_password(longest) != NULL);
    CHECK(config_check_console_password("tab\tinside") != NULL);            // not printable
    CHECK(config_check_console_password("caf\xc3\xa9 au lait") != NULL);    // not ASCII
}

TEST(glitch_detector_setting) {
    CHECK_EQ(config_glitch_mode(CONFIG_GLITCH_DETECTOR_DEFAULT), 4);    // armed, sensitivity 3
    CHECK_EQ(config_glitch_mode(CONFIG_GLITCH_DETECTOR_OFF), 0);
    for (unsigned v = 1; v <= 8; v++)
        CHECK_EQ(config_glitch_mode(v), v);
    CHECK_EQ(config_glitch_mode(200), 4);
}

// --- base64 --------------------------------------------------------------------------------------

TEST(base64_known_values) {
    uint8_t out[16];
    CHECK_EQ(config_base64_decode("", 0, out, sizeof(out)), 0);
    CHECK_EQ(config_base64_decode("Zg==", 4, out, sizeof(out)), 1);
    CHECK_MEM(out, "f", 1);
    CHECK_EQ(config_base64_decode("Zm8=", 4, out, sizeof(out)), 2);
    CHECK_MEM(out, "fo", 2);
    CHECK_EQ(config_base64_decode("Zm9vYmFy", 8, out, sizeof(out)), 6);
    CHECK_MEM(out, "foobar", 6);
    CHECK_EQ(config_base64_decode("+/+/", 4, out, sizeof(out)), 3);
    CHECK_MEM(out, "\xfb\xff\xbf", 3);
}

TEST(base64_rejects_malformed) {
    uint8_t out[16];
    CHECK_EQ(config_base64_decode("Zm9", 3, out, sizeof(out)), -1);         // not a multiple of 4
    CHECK_EQ(config_base64_decode("Zm9v!mFy", 8, out, sizeof(out)), -1);    // bad character
    CHECK_EQ(config_base64_decode("Zg==Zm9v", 8, out, sizeof(out)), -1);    // padding mid-way
    CHECK_EQ(config_base64_decode("Z===", 4, out, sizeof(out)), -1);        // too much padding
    CHECK_EQ(config_base64_decode("Zm=v", 4, out, sizeof(out)), -1);        // data after '='
    CHECK_EQ(config_base64_decode("Zm9vYmFy", 8, out, 5), -1);              // doesn't fit
}

// --- keys ----------------------------------------------------------------------------------------

TEST(parse_ed25519) {
    config_key_t k;
    char type[32];
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    CHECK_EQ(k.len, 51);
    CHECK(!strcmp(k.comment, "alice@laptop"));
    CHECK(!strcmp(config_key_type(&k, type, sizeof(type)), "ssh-ed25519"));
}

TEST(parse_ecdsa) {
    config_key_t k;
    char type[32];
    CHECK(config_key_parse(ECDSA_LINE, &k) == NULL);
    CHECK_EQ(k.len, 104);
    CHECK(!strcmp(k.comment, "bob@desk"));
    CHECK(!strcmp(config_key_type(&k, type, sizeof(type)), "ecdsa-sha2-nistp256"));
}

TEST(parse_without_comment_and_with_extra_spaces) {
    config_key_t k;
    CHECK(config_key_parse("  ssh-ed25519   AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x  ", &k) == NULL);
    CHECK_EQ(k.len, 51);
    CHECK_EQ(k.comment[0], 0);
    CHECK(config_key_parse(ED25519_LINE "\r\n", &k) == NULL);
    CHECK(!strcmp(k.comment, "alice@laptop"));
}

// Minimal base64 encoder, to build crafted key lines.
static void b64_encode(const uint8_t *in, size_t n, char *out) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *out++ = a[v >> 18 & 63];
        *out++ = a[v >> 12 & 63];
        *out++ = i + 1 < n ? a[v >> 6 & 63] : '=';
        *out++ = i + 2 < n ? a[v & 63] : '=';
    }
    *out = '\0';
}

TEST(parse_rejects_mismatched_embedded_type) {
    // A blob of exactly the ed25519 length whose embedded type name differs ("ssh-ed25518").
    config_key_t k;
    char line[200] = "ssh-ed25519 ";
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    k.blob[4 + 10] = '8';
    b64_encode(k.blob, k.len, line + strlen(line));
    CHECK(config_key_parse(line, &k) != NULL);
}

TEST(long_comment_is_truncated) {
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE " with a very long description that goes on and on", &k) == NULL);
    CHECK_EQ(strlen(k.comment), CONFIG_KEY_COMMENT_MAX);
}

TEST(parse_rejects_bad_keys) {
    config_key_t k;
    CHECK(config_key_parse(RSA_LINE, &k) != NULL);                          // unsupported type
    CHECK(config_key_parse("ssh-ed25519", &k) != NULL);                     // no key data
    CHECK(config_key_parse("", &k) != NULL);
    CHECK(config_key_parse("ssh-ed25519 not*base64 x", &k) != NULL);
    // Type in front doesn't match the type inside the blob.
    CHECK(config_key_parse("ecdsa-sha2-nistp256 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x", &k) != NULL);
    // Valid base64 of the right type, truncated: wrong length.
    CHECK(config_key_parse("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0F", &k) != NULL);
    CHECK_EQ(k.len, 0);                                                     // left cleared
}

TEST(key_list_add_find_remove) {
    sos_config_t c;
    config_key_t ed, ec;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &ed) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &ec) == NULL);
    CHECK_EQ(ed.uid_count, 0);                                              // the parser lists no one
    CHECK(config_key_add(&c, &ed) != NULL);                                 // a key needs a user
    CHECK(key_add_root(&c, &ed) == NULL);
    CHECK(key_add_root(&c, &ec) == NULL);
    CHECK(key_add_root(&c, &ed) == NULL);                                   // again: nothing changes
    CHECK_EQ(c.key_count, 2);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK(config_key_find(&c, ed.blob, ed.len));
    CHECK(config_key_find(&c, ec.blob, ec.len));
    CHECK(!config_key_find(&c, ed.blob, ed.len - 1));                       // prefix isn't a match
    CHECK_EQ(config_key_index(&c, ec.blob, ec.len), 1);
    CHECK_EQ(config_key_index(&c, ed.blob, ed.len - 1), -1);
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 1);
    CHECK(!config_key_find(&c, ed.blob, ed.len));
    CHECK(!strcmp(c.keys[0].comment, "bob@desk"));                          // order kept
    CHECK(!config_key_remove(&c, 1));                                       // out of range
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 0);
}

TEST(remove_keeps_order) {
    sos_config_t c;
    config_key_t k;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    for (int i = 0; i < 3; i++) {
        k.blob[k.len - 1] = (uint8_t)i;
        k.comment[0] = (char)('a' + i);
        k.comment[1] = '\0';
        CHECK(key_add_root(&c, &k) == NULL);
    }
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 2);
    CHECK(!strcmp(c.keys[0].comment, "b"));
    CHECK(!strcmp(c.keys[1].comment, "c"));
}

TEST(key_list_capacity) {
    sos_config_t c;
    config_key_t k;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    for (int i = 0; i < CONFIG_MAX_KEYS; i++) {
        k.blob[k.len - 1] = (uint8_t)i;                                     // distinct keys
        CHECK(key_add_root(&c, &k) == NULL);
    }
    k.blob[k.len - 1] = 0xee;
    CHECK(key_add_root(&c, &k) != NULL);                                    // full
    CHECK_EQ(c.key_count, CONFIG_MAX_KEYS);
    // A key already there still gains users when the list is full.
    uint16_t uid;
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    k.blob[k.len - 1] = 3;
    k.uids[0] = uid;
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.key_count, CONFIG_MAX_KEYS);
    CHECK_EQ(c.keys[3].uid_count, 2);
}

// --- users and groups (docs/design/users.md §4.1, groups.md) -------------------------------------

TEST(user_names_follow_the_rule) {
    static const char *const good[] = {
        "a", "alice", "jmartinez", "a1", "a_b", "a-b", "x0123456789abcde",     // 16 characters
        "sshd", "ssh1a", "ssh_1", "consolex", "cro", "lu", "rooter", "r",
        "sk-bob", "sk", "ecdsa", "ecdsa-sha2",              // not how a key type starts
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        CHECK(config_check_username(good[i]) == NULL);
    static const char *const bad[] = {
        "", "root", "console", "cron", "lua", "ssh", "ssh0", "ssh1", "ssh12", "ssh007",
        "ssh-", "ssh-ed25519", "ssh-x", "ecdsa-sha2-x", "ecdsa-sha2-", "sk-ssh-x", "sk-ecdsa-x", "Alice", "ALICE", "1abc", "_a", "-a", "a b", "a.b", "a@b",
        "a+b", "x0123456789abcdef",                                            // 17 characters
        "\xc3\xa9", "al\xc3\xad" "ce", "a\tb", "a/b",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(config_check_username(bad[i]) != NULL);
}

TEST(user_add_gives_stable_uids) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t uid = 0;
    CHECK_EQ(config_next_uid(&c), 1000);
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    CHECK_EQ(uid, 1000);
    CHECK(config_user_add(&c, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1001);
    CHECK_EQ(c.user_count, 2);
    CHECK_EQ(config_user_find(&c, "alice"), 1000);
    CHECK_EQ(config_user_find(&c, "bob"), 1001);
    CHECK_EQ(config_user_find(&c, "root"), 0);
    CHECK_EQ(config_user_find(&c, "carol"), -1);
    CHECK(!strcmp(config_user_name(&c, 0), "root"));
    CHECK(!strcmp(config_user_name(&c, 1001), "bob"));
    CHECK(config_user_name(&c, 1002) == NULL);
    CHECK(config_user_add(&c, "alice", NULL) != NULL);                      // taken
    CHECK(config_user_add(&c, "root", NULL) != NULL);
    CHECK(config_user_add(&c, "Carol", NULL) != NULL);
    CHECK_EQ(c.user_count, 2);
    CHECK_EQ(config_next_uid(&c), 1002);
}

// A removed user's uid is not given again: the next user gets a new one.
TEST(user_uid_is_never_reused) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t uid;
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    CHECK(config_user_add(&c, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1001);
    CHECK(config_user_remove(&c, "bob", NULL) == NULL);                     // the newest one
    CHECK(config_user_add(&c, "carol", &uid) == NULL);
    CHECK_EQ(uid, 1002);
    CHECK(config_user_remove(&c, "alice", NULL) == NULL);
    CHECK(config_user_remove(&c, "carol", NULL) == NULL);
    CHECK_EQ(c.user_count, 0);
    CHECK(config_user_add(&c, "alice", &uid) == NULL);                      // the name may come back
    CHECK_EQ(uid, 1003);                                                    // the uid does not
}

TEST(user_limits) {
    sos_config_t c;
    config_defaults(&c);
    char name[8];
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        snprintf(name, sizeof(name), "user%u", i);
        CHECK(config_user_add(&c, name, NULL) == NULL);
    }
    CHECK_EQ(c.user_count, 7);
    const char *err = config_user_add(&c, "eighth", NULL);
    CHECK(err && strstr(err, "full"));
    CHECK_EQ(c.user_count, 7);
    CHECK_EQ(config_next_uid(&c), 1007);                                    // a refusal gives nothing out
    // The last uids: 65533 is the last one given out; then none are left.
    config_defaults(&c);
    c.next_uid = CONFIG_UID_LAST;
    uint16_t uid;
    CHECK(config_user_add(&c, "late", &uid) == NULL);
    CHECK_EQ(uid, CONFIG_UID_LAST);
    CHECK_EQ(config_next_uid(&c), 0);
    err = config_user_add(&c, "later", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    CHECK_EQ(c.user_count, 1);
}

// A key can be listed for several users (decision 3), and a key already trusted gains users
// instead of being stored twice.
TEST(key_listed_for_two_users) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, bob;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    config_key_t k, again;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    again = k;
    k.uid_count = 2;
    k.uids[0] = CONFIG_UID_ROOT;
    k.uids[1] = alice;
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 2);
    CHECK(config_key_listed(&c, k.blob, k.len, 0));
    CHECK(config_key_listed(&c, k.blob, k.len, alice));
    CHECK(!config_key_listed(&c, k.blob, k.len, bob));
    CHECK(!config_key_listed(&c, k.blob, k.len - 1, 0));
    CHECK(config_key_find(&c, k.blob, k.len));
    // The same key again, for bob and alice: one key, with bob added once; its comment stays.
    again.uid_count = 2;
    again.uids[0] = bob;
    again.uids[1] = alice;
    strcpy(again.comment, "another label");
    CHECK(config_key_add(&c, &again) == NULL);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 3);
    CHECK(!strcmp(c.keys[0].comment, "alice@laptop"));
    CHECK(config_key_listed(&c, k.blob, k.len, bob));
    CHECK_EQ(config_user_key_count(&c, 0), 1);
    CHECK_EQ(config_user_key_count(&c, bob), 1);
    // The same user twice in one call is listed once.
    config_key_t ec;
    CHECK(config_key_parse(ECDSA_LINE, &ec) == NULL);
    ec.uid_count = 3;
    ec.uids[0] = ec.uids[1] = alice;
    ec.uids[2] = CONFIG_UID_ROOT;
    CHECK(config_key_add(&c, &ec) == NULL);
    CHECK_EQ(c.keys[1].uid_count, 2);
    CHECK_EQ(c.keys[1].uids[0], alice);
    CHECK_EQ(c.keys[1].uids[1], 0);
    // A user that doesn't exist, and no user at all, are refused: nothing changes.
    config_key_t third = k;
    third.blob[third.len - 1] ^= 1;
    third.uid_count = 1;
    third.uids[0] = 4242;
    CHECK(config_key_add(&c, &third) != NULL);
    third.uid_count = 0;
    CHECK(config_key_add(&c, &third) != NULL);
    third.uid_count = 2;
    third.uids[0] = 0;
    third.uids[1] = 4242;
    CHECK(config_key_add(&c, &third) != NULL);
    CHECK_EQ(c.key_count, 2);
    // An unknown user is refused for a key already there as well.
    again.uid_count = 1;
    again.uids[0] = 4242;
    CHECK(config_key_add(&c, &again) != NULL);
    CHECK_EQ(c.keys[0].uid_count, 3);
}

TEST(key_remove_user_removes_the_key_with_its_last) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    k.uid_count = 2;
    k.uids[0] = CONFIG_UID_ROOT;
    k.uids[1] = alice;
    CHECK(config_key_add(&c, &k) == NULL);
    bool gone = true;
    CHECK(!config_key_remove_user(&c, 0, 4242, &gone));                     // not listed for them
    CHECK(!gone);
    CHECK(!config_key_remove_user(&c, 1, alice, &gone));                    // no such key
    CHECK(config_key_remove_user(&c, 0, CONFIG_UID_ROOT, &gone));
    CHECK(!gone);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[0].uids[0], alice);
    CHECK_EQ(c.keys[0].uids[1], 0);                                         // no stale entry
    CHECK(!config_key_listed(&c, k.blob, k.len, 0));
    CHECK(config_key_listed(&c, k.blob, k.len, alice));
    CHECK(config_key_remove_user(&c, 0, alice, &gone));
    CHECK(gone);
    CHECK_EQ(c.key_count, 0);
    CHECK(!config_key_find(&c, k.blob, k.len));
    CHECK(all_zero(&c.keys[0], sizeof(c.keys[0])));
}

// The "may sudo" entry (docs/design/sudo.md §4.3): kept in the key's list beside a user other than
// root, going with the last of them, and never a login.
TEST(key_may_sudo) {
    sos_config_t c, before;
    config_defaults(&c);
    uint16_t uid[7];
    static const char *const names[7] = {"alice", "bob", "c", "d", "e", "f", "g"};
    for (unsigned i = 0; i < 7; i++)
        CHECK(config_user_add(&c, names[i], &uid[i]) == NULL);
    config_key_t k, other;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &other) == NULL);
    before = c;
    k.uid_count = 1;
    k.uids[0] = CONFIG_UID_SUDO;
    CHECK(config_key_add(&c, &k) != NULL);                                  // nobody beside it
    k.uid_count = 2;
    k.uids[1] = CONFIG_UID_ROOT;
    CHECK(config_key_add(&c, &k) != NULL);                                  // root isn't enough
    CHECK_MEM(&c, &before, sizeof(c));
    k.uids[1] = uid[0];
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK(config_lists_valid(&c));
    CHECK(config_key_has_user(&c.keys[0], CONFIG_UID_SUDO));
    CHECK(!config_key_listed(&c, k.blob, k.len, CONFIG_UID_ROOT));
    CHECK(config_user_name(&c, CONFIG_UID_SUDO) == NULL);
    CHECK_EQ(config_user_find(&c, "+sudo"), -1);
    // A second key after it: taking the first away takes that one only.
    CHECK(key_add_root(&c, &other) == NULL);
    bool gone = false;
    before = c;
    CHECK(config_key_remove_user(&c, 0, uid[0], &gone));                    // its last user
    CHECK(gone);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].len, other.len);
    c = before;
    CHECK(config_key_remove_user(&c, 0, CONFIG_UID_SUDO, &gone));
    CHECK(!gone);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[0].uids[0], uid[0]);
    // Root stays when the last other user goes, without the mark; `user del` does the same.
    c = before;
    k.uid_count = 1;
    k.uids[0] = CONFIG_UID_ROOT;
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.keys[0].uid_count, 3);
    unsigned removed = 9;
    CHECK(config_user_remove(&c, "alice", &removed) == NULL);
    CHECK_EQ(removed, 0);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[0].uids[0], CONFIG_UID_ROOT);
    CHECK_EQ(c.keys[0].uids[1], 0);
    CHECK(config_lists_valid(&c));
    // Seven users and the mark fill the list: root is one too many, and nothing changes.
    c = before;
    k.uid_count = 7;
    memcpy(k.uids, uid, sizeof(uid));
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.keys[0].uid_count, 8);
    CHECK(config_lists_valid(&c));
    before = c;
    k.uid_count = 1;
    k.uids[0] = CONFIG_UID_ROOT;
    CHECK(config_key_add(&c, &k) != NULL);
    CHECK_MEM(&c, &before, sizeof(c));
}

// Removing a user takes them off every key, and removes the keys they were the only user of;
// a key shared with someone else stays, listed for the other.
TEST(user_remove_with_a_shared_key) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, bob;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    config_key_t k1, k2, k3;
    CHECK(config_key_parse(ED25519_LINE, &k1) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &k2) == NULL);
    k3 = k1;
    k3.blob[k3.len - 1] ^= 1;
    strcpy(k3.comment, "third");
    k1.uid_count = 2;                       // root and alice
    k1.uids[0] = 0;
    k1.uids[1] = alice;
    k2.uid_count = 1;                       // alice alone
    k2.uids[0] = alice;
    k3.uid_count = 2;                       // bob and alice
    k3.uids[0] = bob;
    k3.uids[1] = alice;
    CHECK(config_key_add(&c, &k1) == NULL);
    CHECK(config_key_add(&c, &k2) == NULL);
    CHECK(config_key_add(&c, &k3) == NULL);
    CHECK_EQ(config_user_key_count(&c, alice), 3);
    unsigned keys_removed = 99;
    CHECK(config_user_remove(&c, "alice", &keys_removed) == NULL);
    CHECK_EQ(keys_removed, 1);                                              // k2 only
    CHECK_EQ(c.user_count, 1);
    CHECK_EQ(c.key_count, 2);
    CHECK(config_key_listed(&c, k1.blob, k1.len, 0));                       // root's, as it was
    CHECK(!config_key_listed(&c, k1.blob, k1.len, alice));
    CHECK(!config_key_find(&c, k2.blob, k2.len));
    CHECK(config_key_listed(&c, k3.blob, k3.len, bob));
    CHECK(!strcmp(c.keys[1].comment, "third"));                             // the order kept
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[1].uid_count, 1);
    CHECK(all_zero(&c.keys[2], sizeof(c.keys[2])));
    CHECK(all_zero(&c.users[1], sizeof(c.users[1])));
    // Root can't be removed, and an unknown name isn't a user.
    CHECK(config_user_remove(&c, "root", &keys_removed) != NULL);
    CHECK_EQ(keys_removed, 0);
    CHECK(config_user_remove(&c, "carol", NULL) != NULL);
    CHECK_EQ(c.key_count, 2);
}

// Groups are made from the uid counter, in a space of names they share with the users, and the
// limits are the record's room.
TEST(groups_add_and_remove) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, gid;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_group_add(&c, "dev", &gid) == NULL);
    CHECK_EQ(gid, 1001);                                    // the counter's next id, after alice's
    CHECK_EQ(alice, 1000);
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.next_uid, 1002);
    CHECK_EQ(config_group_find(&c, "dev"), 1001);
    CHECK_EQ(config_group_find(&c, "alice"), -1);           // a user's own group isn't listed
    CHECK(!strcmp(config_group_name(&c, 1001), "dev"));
    CHECK(config_group_name(&c, 1000) == NULL);
    uint16_t bob;
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    CHECK_EQ(bob, 1002);                                    // a uid is never a gid
    // Names: the user's rule, 12 characters, nothing that is a user's, a group's or "nobody".
    static const char *const bad[] = {"Dev", "1dev", "a.b", "", "abcdefghijklm", "nobody",
                                      "console", "cron", "lua", "ssh", "ssh2", "ssh-x",
                                      "ecdsa-sha2-x"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(config_group_add(&c, bad[i], NULL) != NULL);
    CHECK(config_group_add(&c, "abcdefghijkl", NULL) == NULL);      // 12 characters
    CHECK(config_group_remove(&c, "abcdefghijkl") == NULL);         // (it took gid 1003)
    const char *err = config_group_add(&c, "alice", NULL);
    CHECK(err && strstr(err, "user"));
    err = config_group_add(&c, "root", NULL);
    CHECK(err && strstr(err, "user"));
    err = config_group_add(&c, "dev", NULL);
    CHECK(err && strstr(err, "group"));
    err = config_user_add(&c, "dev", NULL);                 // and the reverse
    CHECK(err && strstr(err, "group"));
    CHECK(config_check_groupname("nobody") != NULL);
    CHECK(config_check_username("nobody") != NULL);
    CHECK(config_check_groupname("abcdefghijklm") != NULL);
    CHECK(config_check_username("abcdefghijklm") == NULL);  // 13 characters: a user's, not a group's
    CHECK_EQ(c.group_count, 1);
    // A removed group's gid isn't given out again; the files that have it show the number.
    CHECK(config_group_remove(&c, "dev") == NULL);
    CHECK_EQ(c.group_count, 0);
    CHECK(config_group_name(&c, 1001) == NULL);
    err = config_group_remove(&c, "dev");
    CHECK(err && strstr(err, "no such group"));
    CHECK(config_group_add(&c, "dev", &gid) == NULL);
    CHECK_EQ(gid, 1004);
    // Eight groups, and no ninth.
    for (unsigned i = 1; i < CONFIG_MAX_GROUPS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "g%u", i);
        CHECK(config_group_add(&c, name, NULL) == NULL);
    }
    CHECK_EQ(c.group_count, 8);
    err = config_group_add(&c, "ninth", NULL);
    CHECK(err && strstr(err, "full"));
    CHECK_EQ(c.group_count, 8);
    CHECK_EQ(config_next_uid(&c), 1012);                    // a refusal gives nothing out
    // The ids run out for groups as for users.
    config_defaults(&c);
    c.next_uid = CONFIG_UID_LAST;
    CHECK(config_group_add(&c, "late", &gid) == NULL);
    CHECK_EQ(gid, CONFIG_UID_LAST);
    err = config_group_add(&c, "later", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    err = config_user_add(&c, "x", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.user_count, 0);
}

// Joining and leaving: all or nothing, root in no group, and a user's removal takes them out of
// every group. (There are as many members as there are users, 7: the limit can't be passed.)
TEST(groups_join_and_leave) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t u[CONFIG_MAX_USERS];
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "u%u", i);
        CHECK(config_user_add(&c, name, &u[i]) == NULL);
    }
    CHECK(config_group_add(&c, "dev", NULL) == NULL);
    CHECK(config_group_add(&c, "web", NULL) == NULL);
    unsigned bad = 99;
    const uint16_t two[] = {u[0], u[1]};
    CHECK(config_group_join(&c, "dev", two, 2, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 2);
    CHECK_EQ(c.groups[0].members[0], u[0]);
    CHECK_EQ(c.groups[0].members[1], u[1]);
    CHECK(config_group_has(&c.groups[0], u[1]) && !config_group_has(&c.groups[0], u[2]));
    uint16_t gids[CONFIG_MAX_GROUPS];
    CHECK_EQ(config_user_groups(&c, u[0], gids), 1);
    CHECK_EQ(gids[0], c.groups[0].gid);
    CHECK_EQ(config_user_groups(&c, u[2], gids), 0);
    // A refusal changes nothing, and says which user it is about.
    const uint16_t again[] = {u[2], u[1]};
    const char *err = config_group_join(&c, "dev", again, 2, &bad);
    CHECK(err && strstr(err, "already") && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 2);
    const uint16_t twice[] = {u[2], u[2]};
    err = config_group_join(&c, "dev", twice, 2, &bad);
    CHECK(err && strstr(err, "twice") && bad == 1);
    const uint16_t ghost[] = {u[2], 4242};
    err = config_group_join(&c, "dev", ghost, 2, &bad);
    CHECK(err && strstr(err, "no such user") && bad == 1);
    const uint16_t root[] = {CONFIG_UID_ROOT};
    err = config_group_join(&c, "dev", root, 1, &bad);
    CHECK(err && strstr(err, "root") && bad == 0);
    err = config_group_join(&c, "nope", two, 2, &bad);
    CHECK(err && strstr(err, "no such group") && bad == 2);
    err = config_group_join(&c, "dev", two, 0, &bad);
    CHECK(err != NULL);
    err = config_group_join(&c, "dev", two, 2, NULL);       // no place for the answer: fine
    CHECK(err && strstr(err, "already"));
    CHECK_EQ(c.groups[0].member_count, 2);
    // Seven members: every user.
    const uint16_t five[] = {u[2], u[3], u[4], u[5], u[6]};
    CHECK(config_group_join(&c, "dev", five, 5, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, CONFIG_GROUP_MEMBERS_MAX);
    CHECK(config_group_leave(&c, "dev", &u[6], 1, &bad) == NULL);
    const uint16_t both[] = {u[6], u[0]};
    err = config_group_join(&c, "dev", both, 2, &bad);      // u0 is one: u6 isn't added either
    CHECK(err && strstr(err, "already") && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 6);
    CHECK(config_group_join(&c, "dev", both, 1, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 7);
    // Leaving: the others keep their order, all or nothing.
    const uint16_t gone[] = {u[1], u[3]};
    CHECK(config_group_leave(&c, "dev", gone, 2, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 5);
    const uint16_t order[] = {u[0], u[2], u[4], u[5], u[6]};
    CHECK_MEM(c.groups[0].members, order, sizeof(order));
    CHECK_EQ(c.groups[0].members[5], 0);                    // nothing stale after them
    err = config_group_leave(&c, "dev", gone, 2, &bad);
    CHECK(err && strstr(err, "not a member") && bad == 0);
    const uint16_t mixed[] = {u[0], u[1]};
    err = config_group_leave(&c, "dev", mixed, 2, &bad);
    CHECK(err && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 5);
    err = config_group_leave(&c, "dev", root, 1, &bad);
    CHECK(err && strstr(err, "root"));
    // A user's removal: out of every group.
    CHECK(config_group_join(&c, "web", &u[2], 1, NULL) == NULL);
    CHECK(config_group_join(&c, "web", &u[4], 1, NULL) == NULL);
    CHECK(config_user_remove(&c, "u2", NULL) == NULL);
    CHECK_EQ(c.groups[0].member_count, 4);
    CHECK_EQ(c.groups[0].members[1], u[4]);
    CHECK_EQ(c.groups[0].members[4], 0);
    CHECK_EQ(c.groups[1].member_count, 1);
    CHECK_EQ(c.groups[1].members[0], u[4]);
    CHECK(config_user_remove(&c, "u4", NULL) == NULL);
    CHECK_EQ(c.groups[1].member_count, 0);
    // Removing the group keeps the users, and the groups after it move up.
    CHECK(config_group_remove(&c, "dev") == NULL);
    CHECK_EQ(c.user_count, 5);
    CHECK(!strcmp(c.groups[0].name, "web"));
    CHECK(all_zero(&c.groups[1], sizeof(c.groups) - sizeof(c.groups[0])));
}

// What a settings record may not hold.
TEST(users_as_stored) {
    static sos_config_t a;
    sample(&a, "x");
    uint16_t alice;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_lists_valid(&a));
    static sos_config_t b;
    for (int c = 0; c < 13; c++) {
        b = a;
        switch (c) {
        case 0: strcpy(b.users[0].name, "Alice"); break;
        case 1: strcpy(b.users[0].name, "root"); break;
        case 2: b.users[0].uid = 5; break;
        case 3: b.users[0].uid = 0; break;
        case 4: b.next_uid = b.users[0].uid; break;             // not above the uid
        case 5: b.next_uid = 0; break;
        case 6: b.user_count = CONFIG_MAX_USERS + 1; break;
        case 7: b.keys[0].uid_count = 0; break;                  // a key with no user
        case 8: b.keys[0].uids[0] = 4242; break;                 // a user that doesn't exist
        case 9: b.keys[0].uid_count = 2; b.keys[0].uids[1] = 0; break;   // root twice
        case 11:                                                 // "may sudo" beside root alone
            b.keys[0].uid_count = 2;
            b.keys[0].uids[1] = CONFIG_UID_SUDO;
            break;
        case 10: {                                               // two users with a name
            b.user_count = 2;
            b.users[1] = b.users[0];
            b.users[1].uid++;
            b.next_uid += 1;
            break;
        }
        default: {                                               // the same key twice
            b.key_count = 2;
            b.keys[1] = b.keys[0];
            break;
        }
        }
        CHECK(!config_lists_valid(&b));
    }
    // Names, in full: unterminated.
    b = a;
    memset(b.users[0].name, 'a', sizeof(b.users[0].name));
    CHECK(!config_lists_valid(&b));
    CHECK(config_lists_valid(&a));
}

// What a settings record may not hold.
TEST(groups_as_stored) {
    static sos_config_t a;
    sample(&a, "x");
    uint16_t alice;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_group_add(&a, "dev", NULL) == NULL);
    CHECK(config_group_join(&a, "dev", &alice, 1, NULL) == NULL);
    CHECK(config_lists_valid(&a));
    static sos_config_t b;
    for (int c = 0; c < 12; c++) {
        b = a;
        switch (c) {
        case 0: strcpy(b.groups[0].name, "Dev"); break;
        case 1: strcpy(b.groups[0].name, "alice"); break;       // a user's name
        case 2: strcpy(b.groups[0].name, "root"); break;
        case 3: b.groups[0].gid = alice; break;                 // a user's uid
        case 4: b.groups[0].gid = 5; break;
        case 5: b.next_uid = b.groups[0].gid; break;            // not above the gid
        case 6: b.group_count = CONFIG_MAX_GROUPS + 1; break;
        case 7: b.groups[0].members[0] = 4242; break;           // no such user
        case 8: b.groups[0].members[0] = 0; break;              // root
        case 9: b.groups[0].member_count = 8; break;
        case 10: b.groups[0].members[1] = alice; b.groups[0].member_count = 2; break;  // twice
        default: {                                              // two groups with a name
            b.group_count = 2;
            b.groups[1] = b.groups[0];
            b.groups[1].gid++;
            b.next_uid += 1;
            break;
        }
        }
        CHECK(!config_lists_valid(&b));
    }
    b = a;
    memset(b.groups[0].name, 'a', sizeof(b.groups[0].name));    // unterminated
    CHECK(!config_lists_valid(&b));
    CHECK(config_lists_valid(&a));
}

// --- Wi-Fi networks ------------------------------------------------------------------------------

static void check_net(const sos_config_t *c, unsigned i, const char *ssid, const char *password) {
    config_wifi_net_t n;
    CHECK(config_wifi_get(c, i, &n));
    CHECK(!strcmp(n.ssid, ssid));
    CHECK(!strcmp(n.password, password));
}

TEST(wifi_list_add_remove_prefer) {
    sos_config_t c;
    config_defaults(&c);
    CHECK_EQ(config_wifi_count(&c), 0);
    config_wifi_net_t n;
    CHECK(!config_wifi_get(&c, 0, &n));
    CHECK(config_wifi_add(&c, "home", "correct horse") == NULL);    // first: into wifi_ssid
    CHECK(!strcmp(c.wifi[0].ssid, "home"));
    CHECK(config_wifi_add(&c, "phone", "") == NULL);                // open network
    CHECK(config_wifi_add(&c, "work", "battery staple") == NULL);
    CHECK_EQ(config_wifi_count(&c), 3);
    check_net(&c, 1, "phone", "");
    check_net(&c, 2, "work", "battery staple");
    CHECK_EQ(config_wifi_find(&c, "work"), 2);
    CHECK_EQ(config_wifi_find(&c, "nope"), -1);
    CHECK(config_wifi_add(&c, "work", "") != NULL);                 // already saved
    CHECK(config_wifi_add(&c, "", "") != NULL);
    CHECK(config_wifi_add(&c, "x", "short") != NULL);
    CHECK_EQ(config_wifi_count(&c), 3);

    CHECK(config_wifi_prefer(&c, 2));                               // work, home, phone
    check_net(&c, 0, "work", "battery staple");
    check_net(&c, 1, "home", "correct horse");
    check_net(&c, 2, "phone", "");
    CHECK(!config_wifi_prefer(&c, 3));

    CHECK(config_wifi_remove(&c, 0));                               // home, phone
    CHECK_EQ(config_wifi_count(&c), 2);
    check_net(&c, 0, "home", "correct horse");
    check_net(&c, 1, "phone", "");
    CHECK_EQ(c.wifi[2].ssid[0], 0);                           // nothing left behind
    CHECK(!config_wifi_remove(&c, 2));
    CHECK(config_wifi_remove(&c, 1));
    CHECK(config_wifi_remove(&c, 0));
    CHECK_EQ(config_wifi_count(&c), 0);
    CHECK_EQ(c.wifi[0].ssid[0], 0);
    CHECK_EQ(c.wifi[0].password[0], 0);
}

// A network's key (net/wifi_psk.h) goes with its name and passphrase, and with nothing else.
TEST(wifi_keys_follow_their_networks) {
    sos_config_t c;
    config_defaults(&c);
    uint8_t psk[CONFIG_WIFI_PSK_LEN], check[CONFIG_WIFI_PSK_CHECK_LEN];
    uint8_t none[CONFIG_WIFI_PSK_LEN] = {0};
    memset(psk, 0x11, sizeof(psk));
    memset(check, 0x22, sizeof(check));
    CHECK(config_wifi_add(&c, "home", "correct horse") == NULL);
    CHECK(config_wifi_add(&c, "phone", "") == NULL);
    CHECK(config_wifi_add(&c, "work", "battery staple") == NULL);
    CHECK(!config_wifi_has_psk(&c.wifi[0]));

    // Only for the network of this name with this passphrase, never for an open one, never zeros.
    CHECK(!config_wifi_set_psk(&c, "nope", "correct horse", psk, check));
    CHECK(!config_wifi_set_psk(&c, "home", "another horse", psk, check));
    CHECK(!config_wifi_set_psk(&c, "phone", "", psk, check));
    CHECK(!config_wifi_set_psk(&c, "home", "correct horse", none, check));
    for (unsigned i = 0; i < 3; i++)
        CHECK(!config_wifi_has_psk(&c.wifi[i]) &&
              !memcmp(c.wifi[i].psk_check, none, sizeof(c.wifi[i].psk_check)));
    CHECK(config_wifi_set_psk(&c, "home", "correct horse", psk, check));
    CHECK(config_wifi_has_psk(&c.wifi[0]) && !config_wifi_has_psk(&c.wifi[2]));
    CHECK(!memcmp(c.wifi[0].psk, psk, sizeof(psk)) &&
          !memcmp(c.wifi[0].psk_check, check, sizeof(check)));
    CHECK(config_lists_valid(&c));
    none[31] = 1;                                                   // one bit is a key
    CHECK(config_wifi_set_psk(&c, "work", "battery staple", none, check));
    CHECK(config_wifi_has_psk(&c.wifi[2]));

    // It moves with its network, and is copied with it.
    CHECK(config_wifi_prefer(&c, 2));                               // work, home, phone
    CHECK(!memcmp(c.wifi[1].psk, psk, sizeof(psk)) && !memcmp(c.wifi[0].psk, none, sizeof(none)));
    CHECK(config_wifi_remove(&c, 0));                               // home, phone
    CHECK(!memcmp(c.wifi[0].psk, psk, sizeof(psk)) && !config_wifi_has_psk(&c.wifi[1]));
    CHECK(!config_wifi_has_psk(&c.wifi[2]) && !config_wifi_has_psk(&c.wifi[CONFIG_WIFI_NETS - 1]));
    config_wifi_net_t n;
    CHECK(config_wifi_get(&c, 0, &n) && !memcmp(n.psk, psk, sizeof(psk)));

    // Taken away by name; gone with the network, and with a new passphrase for the name.
    CHECK(!config_wifi_clear_psk(&c, "nope"));
    CHECK(config_wifi_clear_psk(&c, "home"));
    none[31] = 0;
    CHECK(!config_wifi_has_psk(&c.wifi[0]) && !memcmp(c.wifi[0].psk_check, none, sizeof(check)));
    CHECK(config_wifi_set_psk(&c, "home", "correct horse", psk, check));
    CHECK(config_wifi_set_first(&c, "home", "another horse") == NULL);
    CHECK(!config_wifi_has_psk(&c.wifi[0]) && !memcmp(c.wifi[0].psk_check, none, sizeof(check)));
    CHECK(config_wifi_set_psk(&c, "home", "another horse", psk, check));
    CHECK(config_wifi_add(&c, "work", "battery staple") == NULL);   // home, phone, work
    CHECK(config_wifi_set_first(&c, "work", "battery staple") == NULL);     // home is replaced
    CHECK_EQ(config_wifi_count(&c), 2);
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++)
        CHECK(!config_wifi_has_psk(&c.wifi[i]));
    CHECK(config_wifi_set_psk(&c, "work", "battery staple", psk, check));
    CHECK(config_wifi_remove(&c, 0));
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++)
        CHECK(!config_wifi_has_psk(&c.wifi[i]));

    // No key without a passphrase.
    CHECK(config_lists_valid(&c));
    memcpy(c.wifi[0].psk, psk, sizeof(psk));                        // phone, open
    CHECK(!config_lists_valid(&c));
    memset(c.wifi[0].psk, 0, sizeof(psk));
    memcpy(c.wifi[3].psk, psk, sizeof(psk));                        // an entry not in use
    CHECK(!config_lists_valid(&c));
}

TEST(wifi_list_capacity) {
    sos_config_t c;
    config_defaults(&c);
    char name[8];
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        snprintf(name, sizeof(name), "net%u", i);
        CHECK(config_wifi_add(&c, name, "") == NULL);
    }
    CHECK_EQ(config_wifi_count(&c), CONFIG_WIFI_NETS);
    CHECK(config_wifi_add(&c, "one more", "") != NULL);
    CHECK(config_wifi_prefer(&c, CONFIG_WIFI_NETS - 1));
    check_net(&c, 0, "net4", "");
    check_net(&c, CONFIG_WIFI_NETS - 1, "net3", "");
}

TEST(wifi_set_first_replaces_and_drops_a_duplicate) {
    sos_config_t c;
    config_defaults(&c);
    CHECK(config_wifi_set_first(&c, "home", "") == NULL);           // as the only one
    CHECK_EQ(config_wifi_count(&c), 1);
    CHECK(config_wifi_add(&c, "phone", "") == NULL);
    CHECK(config_wifi_add(&c, "work", "") == NULL);
    CHECK(config_wifi_set_first(&c, "cafe", "espresso!") == NULL);  // home is replaced
    CHECK_EQ(config_wifi_count(&c), 3);
    check_net(&c, 0, "cafe", "espresso!");
    CHECK(config_wifi_set_first(&c, "work", "new password") == NULL);   // moves up, once
    CHECK_EQ(config_wifi_count(&c), 2);
    check_net(&c, 0, "work", "new password");
    check_net(&c, 1, "phone", "");
    CHECK(config_wifi_set_first(&c, "x", "short") != NULL);
    check_net(&c, 0, "work", "new password");
}

TEST(networks_as_stored) {
    static sos_config_t a, b;
    sample(&a, "x");
    CHECK(config_wifi_add(&a, "two", "") == NULL);
    CHECK(config_lists_valid(&a));
    b = a;
    memset(b.wifi[0].ssid, 0, sizeof(b.wifi[0].ssid));          // a password without a name
    CHECK(!config_lists_valid(&b));
    memset(b.wifi[0].password, 0, sizeof(b.wifi[0].password));  // a gap in the list
    CHECK(!config_lists_valid(&b));
    b = a;
    strcpy(b.wifi[1].password, "short");
    CHECK(!config_lists_valid(&b));
    b = a;
    memset(b.wifi[1].ssid, 'a', sizeof(b.wifi[1].ssid));        // unterminated
    CHECK(!config_lists_valid(&b));
}

// --- CRC -----------------------------------------------------------------------------------------

TEST(crc32_known_value) {
    CHECK_EQ(config_crc32("123456789", 9), 0xcbf43926u);                    // standard check value
}

// Joined with WPA3: the mark goes with the name and passphrase, and takes WPA2's key away.
TEST(wpa3_marks_follow_their_networks) {
    sos_config_t c;
    config_defaults(&c);
    uint8_t psk[CONFIG_WIFI_PSK_LEN], check[CONFIG_WIFI_PSK_CHECK_LEN];
    memset(psk, 0x11, sizeof(psk));
    memset(check, 0x22, sizeof(check));
    CHECK(config_wifi_add(&c, "home", "correct horse") == NULL);
    CHECK(config_wifi_add(&c, "phone", "") == NULL);
    CHECK(config_wifi_set_psk(&c, "home", "correct horse", psk, check));
    CHECK(!config_wifi_set_wpa3(&c, "nope", "correct horse"));
    CHECK(!config_wifi_set_wpa3(&c, "home", "another horse"));
    CHECK(!config_wifi_set_wpa3(&c, "phone", ""));
    CHECK(!c.wifi[0].wpa3 && !c.wifi[1].wpa3 && config_wifi_has_psk(&c.wifi[0]));
    CHECK(config_wifi_set_wpa3(&c, "home", "correct horse"));
    CHECK(c.wifi[0].wpa3 == 1 && !config_wifi_has_psk(&c.wifi[0]) && config_lists_valid(&c));
    CHECK(config_wifi_prefer(&c, 1));                               // phone, home
    CHECK(!c.wifi[0].wpa3 && c.wifi[1].wpa3 == 1);
    CHECK(config_wifi_set_first(&c, "home", "correct horse") == NULL);      // saved again: forgotten
    CHECK(!c.wifi[0].wpa3 && !c.wifi[1].wpa3);
    CHECK(config_wifi_set_wpa3(&c, "home", "correct horse") && config_wifi_remove(&c, 0));
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++)
        CHECK(!c.wifi[i].wpa3);
    c.wifi[0].wpa3 = 1;                                             // no network, no mark
    CHECK(!config_lists_valid(&c));
}

TEST_MAIN(
    RUN(wpa3_marks_follow_their_networks);
    RUN(ipv4_parse);
    RUN(dns_servers_checked);
    RUN(static_ip_checked);
    RUN(wifi_country_checked);
    RUN(ssid_rules);
    RUN(password_rules);
    RUN(hostname_rules);
    RUN(ntp_server_rules);
    RUN(console_password_checks);
    RUN(glitch_detector_setting);
    RUN(base64_known_values);
    RUN(base64_rejects_malformed);
    RUN(parse_ed25519);
    RUN(parse_ecdsa);
    RUN(parse_without_comment_and_with_extra_spaces);
    RUN(parse_rejects_mismatched_embedded_type);
    RUN(long_comment_is_truncated);
    RUN(parse_rejects_bad_keys);
    RUN(key_list_add_find_remove);
    RUN(remove_keeps_order);
    RUN(key_list_capacity);
    RUN(user_names_follow_the_rule);
    RUN(user_add_gives_stable_uids);
    RUN(key_may_sudo);
    RUN(user_uid_is_never_reused);
    RUN(user_limits);
    RUN(key_listed_for_two_users);
    RUN(key_remove_user_removes_the_key_with_its_last);
    RUN(user_remove_with_a_shared_key);
    RUN(groups_add_and_remove);
    RUN(groups_join_and_leave);
    RUN(users_as_stored);
    RUN(groups_as_stored);
    RUN(wifi_retries_parsed);
    RUN(mac_parsed_and_checked);
    RUN(wifi_list_add_remove_prefer);
    RUN(wifi_keys_follow_their_networks);
    RUN(wifi_list_capacity);
    RUN(wifi_set_first_replaces_and_drops_a_duplicate);
    RUN(networks_as_stored);
    RUN(crc32_known_value);
)
