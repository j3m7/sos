// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw.c, the filter for incoming traffic: every line of docs/design/firewall.md §2 and §3.2.

#include "test.h"

#include <stdlib.h>

#include "net/fw.h"

#define US      0xc0a80132u                 // 192.168.1.50
#define THEM    0xc0a80109u                 // 192.168.1.9

static uint8_t pkt[128];

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v & 0xffff);
}

static void sum(uint8_t *p) {
    uint32_t s = 0;
    put16(p + 10, 0);
    for (unsigned i = 0; i < (p[0] & 15u) * 4u; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    put16(p + 10, ~s & 0xffff);
}

static size_t ip(uint8_t *p, uint8_t protocol, uint32_t from, uint32_t to, size_t data) {
    memset(p, 0, 20 + data);
    p[0] = 0x45;
    put16(p + 2, (unsigned)(20 + data));
    p[8] = 64;
    p[9] = protocol;
    put32(p + 12, from);
    put32(p + 16, to);
    sum(p);
    return 20 + data;
}

static size_t tcp(uint8_t flags, unsigned port) {
    size_t n = ip(pkt, FW_TCP, THEM, US, 20);
    put16(pkt + 20, 40000);
    put16(pkt + 22, port);
    pkt[32] = 0x50;
    pkt[33] = flags;
    return n;
}

static size_t udp(unsigned port) {
    size_t n = ip(pkt, FW_UDP, THEM, US, 12);
    put16(pkt + 20, 53);
    put16(pkt + 22, port);
    put16(pkt + 24, 12);
    return n;
}

static size_t icmp(uint8_t type, unsigned id) {
    size_t n = ip(pkt, FW_ICMP, THEM, US, 16);
    pkt[20] = type;
    put16(pkt + 24, id);
    return n;
}

// Read from a block of just the bytes there are, so that a read past them is seen.
static bool read_n(fw_packet_t *p, size_t have, size_t total) {
    uint8_t *b = malloc(have ? have : 1);
    memcpy(b, pkt, have);
    bool ok = fw_read(p, FW_WIFI, b, have, total);
    free(b);
    return ok;
}

static fw_packet_t got(size_t n) {
    fw_packet_t p;
    CHECK(read_n(&p, n < FW_HEAD ? n : FW_HEAD, n));
    CHECK_EQ(p.len, n);
    return p;
}

TEST(headers) {
    fw_packet_t p = got(tcp(FW_TCP_SYN, 22));
    CHECK_EQ(p.protocol, FW_TCP);
    CHECK_EQ(p.from, THEM);
    CHECK_EQ(p.to, US);
    CHECK_EQ(p.from_port, 40000);
    CHECK_EQ(p.to_port, 22);
    CHECK_EQ(p.tcp_flags, FW_TCP_SYN);
    p = got(udp(5000));
    CHECK_EQ(p.to_port, 5000);
    p = got(icmp(FW_ECHO, 0x1234));
    CHECK_EQ(p.icmp_type, FW_ECHO);
    CHECK_EQ(p.icmp_id, 0x1234);
    p = got(ip(pkt, 47, THEM, US, 0));
    CHECK_EQ(p.protocol, 47);

    size_t n = tcp(FW_TCP_SYN, 22);         // padding after it, as on Ethernet
    CHECK(read_n(&p, 46, 46));
    CHECK_EQ(p.len, n);
}

TEST(broken_headers) {
    fw_packet_t p;
    size_t n = tcp(FW_TCP_SYN, 22);
    for (size_t have = 0; have < n; have++)
        CHECK(!read_n(&p, have, have));     // cut anywhere
    CHECK(!read_n(&p, n, n - 1));
#define BAD(change) do { n = tcp(FW_TCP_SYN, 22); change; sum(pkt); CHECK(!read_n(&p, n, n)); } while (0)
    BAD(pkt[0] = 0x65);
    BAD(pkt[0] = 0x44);
    BAD(pkt[0] = 0x46);                     // options
    BAD(put16(pkt + 2, 19));
    BAD(put16(pkt + 2, 41));
    BAD(pkt[6] = 0x20);                     // the first of several fragments
    BAD(pkt[7] = 1);                        // and a later one
    BAD(pkt[32] = 0x40);                    // TCP's own header, too short
    BAD(pkt[32] = 0x60);                    // and longer than the packet
    n = tcp(FW_TCP_SYN, 22);
    pkt[6] = 0x40;                          // "don't fragment" is no fragment
    sum(pkt);
    CHECK(read_n(&p, n, n));
    pkt[10] ^= 1;
    CHECK(!read_n(&p, n, n));
    n = udp(1);
    put16(pkt + 24, 7);
    CHECK(!read_n(&p, n, n));
    put16(pkt + 24, 13);
    CHECK(!read_n(&p, n, n));
    n = ip(pkt, FW_UDP, THEM, US, 7);
    CHECK(!read_n(&p, n, n));
    n = ip(pkt, FW_ICMP, THEM, US, 7);
    CHECK(!read_n(&p, n, n));
}

TEST(quotes) {
    static const uint8_t errors[] = {3, 4, 5, 11, 12};
    for (unsigned i = 0; i < 5; i++) {
        size_t n = ip(pkt, FW_ICMP, THEM, US, 8 + 28);
        pkt[20] = errors[i];
        ip(pkt + 28, FW_ICMP, US, 0x08080808, 8);
        pkt[48] = FW_ECHO;
        put16(pkt + 52, 0xbeef);
        fw_packet_t p = got(n);
        CHECK(p.quotes_echo);
        CHECK_EQ(p.quoted_from, US);
        CHECK_EQ(p.quoted_to, 0x08080808);
        CHECK_EQ(p.quoted_id, 0xbeef);
        put16(pkt + 2, 20 + 8 + 27);        // a byte short: no quote, but a good packet
        sum(pkt);
        CHECK(read_n(&p, 55, 55) && !p.quotes_echo);
        put16(pkt + 2, 56);
        sum(pkt);
        pkt[48] = FW_ECHO_REPLY;
        CHECK(!got(n).quotes_echo);
        pkt[48] = FW_ECHO;
        pkt[37] = FW_UDP;
        CHECK(!got(n).quotes_echo);
        pkt[37] = FW_ICMP;
        pkt[35] = 1;                        // a later fragment has no ICMP header
        CHECK(!got(n).quotes_echo);
        pkt[35] = 0;
        pkt[20] = 13;                       // a timestamp request quotes nothing
        CHECK(!got(n).quotes_echo);
    }
}

static fw_set_t set;
static fw_limit_t limit;
static uint32_t now;
static int rule;

static void rules(const char *a, const char *b, const char *c) {
    const char *text[] = {a, b, c};
    memset(&set, 0, sizeof(set));
    set.open[FW_WIFI] = true;
    set.ssh_port = 22;
    set.http_port = 80;
    for (unsigned i = 0; i < 3 && text[i]; i++)
        CHECK(!fw_rule_parse(&set.rule[set.rules++], text[i]));
}

static fw_action_t act(size_t n, fw_socket_t socket, bool for_us) {
    fw_packet_t p = got(n);
    now += 1000;                            // the limits are another test's
    return fw_decide(&set, &limit, &p, socket, for_us, now, &rule);
}

// docs/design/firewall.md §3.2, line by line: allowed, dropped, rejected.
TEST(answers_by_protocol) {
    static const char *const all[] = {"allow any", "drop any", "reject any"};
    for (unsigned v = 0; v < 3; v++) {
        rules(all[v], NULL, NULL);
#define LINE(packet, socket, reject) \
        CHECK_EQ(act(packet, socket, true), v == 0 ? FW_TAKE : v == 1 ? FW_SILENT : (reject)); \
        CHECK_EQ(act(packet, socket, false), v == 0 ? FW_TAKE : FW_SILENT); \
        CHECK_EQ(act(packet, FW_ANSWERS, true), FW_TAKE); \
        CHECK_EQ(rule, -1)
        LINE(tcp(FW_TCP_SYN, 22), FW_LISTENS, FW_RESET);
        LINE(tcp(FW_TCP_SYN, 23), FW_NO_SOCKET, FW_RESET);
        LINE(tcp(FW_TCP_ACK, 22), FW_NO_SOCKET, FW_RESET);
        LINE(tcp(FW_TCP_RST, 22), FW_NO_SOCKET, FW_SILENT);     // no reset for a reset
        LINE(icmp(FW_ECHO, 1), FW_NO_SOCKET, FW_PROHIBITED);
        LINE(icmp(FW_ECHO_REPLY, 1), FW_NO_SOCKET, FW_SILENT);
        LINE(icmp(FW_UNREACHABLE, 1), FW_NO_SOCKET, FW_SILENT);
        LINE(icmp(FW_TIME_EXCEEDED, 1), FW_NO_SOCKET, FW_SILENT);
        LINE(icmp(13, 1), FW_NO_SOCKET, FW_SILENT);
        LINE(udp(5000), FW_NO_SOCKET, FW_NO_PORT);
        LINE(ip(pkt, 47, THEM, US, 4), FW_NO_SOCKET, FW_NO_PROTOCOL);
    }
}

TEST(first_rule_that_fits) {
    rules("allow ssh from 192.168.1.9 on wifi", "drop ssh", "reject udp 5000 from 192.168.0.0/16");
    fw_packet_t p = got(tcp(FW_TCP_SYN, 22));
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_ALLOW);
    CHECK_EQ(rule, 0);
    p.from++;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_DROP);
    CHECK_EQ(rule, 1);
    p.from--;
    p.interface = FW_WG;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_DROP);
    CHECK_EQ(rule, 1);
    p.to_port = 80;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_DROP);       // wg's policy
    CHECK_EQ(rule, -1);
    p.interface = FW_WIFI;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_ALLOW);      // and Wi-Fi's
    CHECK_EQ(rule, -1);
    set.ssh_port = 2222;                                // the rule follows the service
    p.to_port = 22;
    p.from++;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_ALLOW);
    p.to_port = 2222;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_DROP);
    set.ssh_port = 0;                                   // not running: no port is its
    p.to_port = 0;
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_ALLOW);
    p = got(udp(5000));
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_REJECT);
    CHECK_EQ(rule, 2);
    p.from = 0xc0a90109;                                // 192.169.1.9
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_ALLOW);
    p.interface = 7;                                    // one there isn't
    CHECK_EQ(fw_judge(&set, &p, &rule), FW_DROP);
}

TEST(zeros_are_closed) {
    static const fw_set_t zero;
    for (uint8_t i = 0; i < FW_INTERFACES; i++) {
        fw_packet_t p = got(tcp(FW_TCP_SYN, 22));
        p.interface = i;
        CHECK_EQ(fw_judge(&zero, &p, &rule), FW_DROP);
        CHECK_EQ(fw_decide(&zero, &limit, &p, FW_LISTENS, true, 0, &rule), FW_SILENT);
    }
}

static unsigned burst(size_t n, fw_socket_t socket, unsigned count, uint32_t step) {
    fw_packet_t p = got(n);
    unsigned out = 0;
    for (unsigned i = 0; i < count; i++, now += step) {
        fw_action_t a = fw_decide(&set, &limit, &p, socket, true, now, &rule);
        out += a != FW_LIMITED && a != FW_SILENT;
    }
    return out;
}

TEST(limits) {
    rules(NULL, NULL, NULL);
    memset(&limit, 0, sizeof(limit));
    now = 0xfffffff0;                                   // the clock's ms wrap on the way
    CHECK_EQ(burst(icmp(FW_ECHO, 1), FW_NO_SOCKET, 100, 0), 20);
    CHECK_EQ(burst(tcp(FW_TCP_SYN, 23), FW_NO_SOCKET, 50, 0), 10);      // on their own
    CHECK_EQ(burst(udp(9), FW_NO_SOCKET, 50, 0), 0);                    // with the resets
    CHECK_EQ(burst(tcp(FW_TCP_SYN, 22), FW_LISTENS, 50, 0), 50);        // draws no refusal
    CHECK_EQ(burst(tcp(FW_TCP_ACK, 22), FW_ANSWERS, 50, 0), 50);
    CHECK_EQ(burst(tcp(FW_TCP_RST, 22), FW_NO_SOCKET, 50, 0), 50);
    now += 100;
    CHECK_EQ(burst(icmp(FW_ECHO, 1), FW_NO_SOCKET, 100, 0), 2);
    CHECK_EQ(burst(udp(9), FW_NO_SOCKET, 100, 0), 1);
    unsigned n = burst(icmp(FW_ECHO, 1), FW_NO_SOCKET, 10000, 1);       // 10 s
    CHECK(n >= 199 && n <= 201);
    now += 1000000;                                     // a long rest saves up one second's
    CHECK_EQ(burst(icmp(FW_ECHO, 1), FW_NO_SOCKET, 100, 0), 20);
    rules("reject ping", NULL, NULL);                   // counts as a refusal
    now += 1000;
    CHECK_EQ(burst(icmp(FW_ECHO, 1), FW_NO_SOCKET, 100, 0), 10);
}

TEST(text) {
    static const struct {
        const char *in, *out;               // out NULL: as it is
    } good[] = {
        {"drop ssh from any on any", NULL},
        {"allow ssh from 192.168.1.0/24 on wifi", NULL},
        {"reject udp from any on wg", NULL},
        {"drop udp 65535 from 10.1.2.3 on wg", NULL},
        {"drop icmp from any on wg", NULL},
        {"allow icmp time-exceeded from any on any", NULL},
        {"drop icmp 13 from any on any", NULL},
        {"drop proto 47 from any on any", NULL},
        {"drop proto 0 from any on any", NULL},
        {"allow tcp 8080 from 128.0.0.0/1 on any", NULL},
        {"drop ping", "drop ping from any on any"},
        {"drop icmp echo", "drop ping from any on any"},
        {"drop icmp 8 on wg", "drop ping from any on wg"},
        {" allow\thttp  from 10.1.2.3/8 ", "allow http from 10.0.0.0/8 on any"},
        {"drop any from 1.2.3.4/32", "drop any from 1.2.3.4 on any"},
        {"drop any from 1.2.3.4/0", "drop any from any on any"},
    };
    static const char *const bad[] = {
        "", "drop", "deny ssh", "drop shh", "drop from any", "drop proto", "drop proto from any",
        "drop proto 256", "drop tcp 0", "drop tcp 65536", "drop udp x", "drop icmp 256",
        "drop icmp ech", "drop ssh 22", "drop ping 1", "drop any from", "drop any from 1.2.3",
        "drop any from 1.2.3.4.5", "drop any from 1.2.3.256", "drop any from 1.2.3.4/33",
        "drop any from 1.2.3.4/", "drop any from /8", "drop any from 1..3.4", "drop any on",
        "drop any on eth0", "drop any on wifi from any", "drop any from any on any now",
        "drop proto 00000000000000000000000000047", "drop any from 000000000000000000001.2.3.4",
        "drop any from any on wifiwifiwifiwifiwifiwifiwifi", "drop tcp -1", "drop tcp 22x",
    };
    char out[FW_RULE_TEXT];
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        fw_rule_t r;
        const char *err = fw_rule_parse(&r, good[i].in);
        CHECK(!err);
        fw_rule_text(&r, out);
        if (strcmp(out, good[i].out ? good[i].out : good[i].in))
            printf("%s\n", out);
        CHECK(!strcmp(out, good[i].out ? good[i].out : good[i].in));
        uint8_t saved[FW_RULE_LEN];
        fw_set_t s;
        fw_rule_save(&r, saved);
        CHECK(fw_rules_load(&s, saved, sizeof(saved)));
        CHECK_EQ(s.rules, 1);
        fw_rule_text(&s.rule[0], out);
        CHECK(!strcmp(out, good[i].out ? good[i].out : good[i].in));
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        fw_rule_t r;
        if (!fw_rule_parse(&r, bad[i]))
            printf("taken: %s\n", bad[i]);
        CHECK(fw_rule_parse(&r, bad[i]));
    }
    CHECK_EQ(fw_interface_number("wg"), FW_WG);
    CHECK_EQ(fw_interface_number("any"), -1);
    CHECK(!fw_interface_name(FW_INTERFACES));
}

TEST(saved_rules) {
    fw_rule_t r;
    CHECK(!fw_rule_parse(&r, "drop tcp 513 from 10.0.0.0/8 on wg"));
    uint8_t one[FW_RULE_LEN], many[(FW_RULES + 1) * FW_RULE_LEN];
    fw_rule_save(&r, one);
    static const uint8_t want[FW_RULE_LEN] = {0, 6, 1, 2, 10, 0, 0, 0, 8, 1, 0, 0};
    CHECK_MEM(one, want, sizeof(want));                 // the format: it never changes
    for (unsigned i = 0; i <= FW_RULES; i++)
        memcpy(many + i * FW_RULE_LEN, one, FW_RULE_LEN);
    fw_set_t s;
    CHECK(fw_rules_load(&s, many, 0) && !s.rules);
    CHECK(fw_rules_load(&s, many, FW_RULES * FW_RULE_LEN));
    CHECK_EQ(s.rules, FW_RULES);
    CHECK(!fw_rules_load(&s, many, sizeof(many)) && !s.rules);
    CHECK(!fw_rules_load(&s, many, FW_RULE_LEN + 1) && !s.rules);
    static const uint8_t wrong[][2] = {{0, 3}, {1, FW_WHATS}, {1, FW_SSH}, {7, 1}, {8, 33}, {8, 4},
                                       {9, FW_INTERFACES}, {10, 1}, {11, 1}, {1, FW_PROTOCOL}};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        CHECK(fw_rules_load(&s, many, 2 * FW_RULE_LEN));
        many[FW_RULE_LEN + wrong[i][0]] = wrong[i][1];  // in the second: none is taken
        CHECK(!fw_rules_load(&s, many, 2 * FW_RULE_LEN) && !s.rules);
        memcpy(many + FW_RULE_LEN, one, FW_RULE_LEN);
    }
}

TEST_MAIN(RUN(headers); RUN(broken_headers); RUN(quotes); RUN(answers_by_protocol);
          RUN(first_rule_that_fits); RUN(zeros_are_closed); RUN(limits); RUN(text);
          RUN(saved_rules);)
