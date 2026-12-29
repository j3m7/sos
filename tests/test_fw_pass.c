// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw_pass.c: what passes between the board's own network and the joined one. Its place in front of
// lwIP is tested in test_fw_in.c.

#include <string.h>

#include "test.h"

#include "net/fw_pass.h"

#define CLIENT  0xc0a8070au                 // 192.168.7.10
#define OTHER   0xc0a8070bu
#define HOST    0x0a000009u
#define SECOND  0x0a00000au

static fw_set_t set;
static fw_flows_t flows;
static fw_limit_t limit[FW_INTERFACES];
static uint32_t now;
static int rule;

static void fresh(const char *const *rules) {
    memset(&set, 0, sizeof(set));
    memset(&flows, 0, sizeof(flows));
    memset(limit, 0, sizeof(limit));
    for (; rules && *rules; rules++) {
        fw_rule_t r;
        CHECK(!fw_rule_parse(&r, *rules));
        fw_rule_put(&set, &r, set.rules);
    }
}

static fw_action_t pass(fw_packet_t p) {
    p.passes = true;
    p.interface = p.from >> 8 == CLIENT >> 8 ? FW_AP : FW_WIFI;
    if (!p.ttl)
        p.ttl = 64;
    return fw_pass(&set, &flows, &limit[p.interface], &p, now, &rule);
}

static fw_action_t tcp(uint32_t from, uint32_t to, unsigned port, uint8_t flags) {
    return pass((fw_packet_t){.protocol = FW_TCP, .from = from, .to = to, .from_port = 4000, .to_port = (uint16_t)port,
                              .tcp_flags = flags});
}
static fw_action_t udp(uint32_t from, uint32_t to, unsigned from_port, unsigned to_port) {
    return pass((fw_packet_t){.protocol = FW_UDP, .from = from, .to = to, .from_port = (uint16_t)from_port,
                              .to_port = (uint16_t)to_port});
}
static fw_action_t icmp(uint32_t from, uint32_t to, uint8_t type, unsigned id) {
    return pass((fw_packet_t){.protocol = FW_ICMP, .from = from, .to = to, .icmp_type = type, .icmp_id = (uint16_t)id});
}
// An error about a packet of `to`'s.
static fw_packet_t error(uint32_t from, uint32_t to, uint8_t type, uint8_t about, uint32_t about_to, unsigned a,
                         unsigned b) {
    return (fw_packet_t){.protocol = FW_ICMP, .from = from, .to = to, .icmp_type = type, .quoted_protocol = about,
                         .quotes_echo = about == FW_ICMP, .quoted_from = to, .quoted_to = about_to,
                         .quoted_id = (uint16_t)a, .quoted_from_port = (uint16_t)a, .quoted_to_port = (uint16_t)b};
}

TEST(clients_begin_and_the_lan_answers) {
    fresh(NULL);
    CHECK_EQ(tcp(CLIENT, HOST, 22, FW_TCP_SYN), FW_TAKE);
    CHECK_EQ(tcp(HOST, CLIENT, 4000, FW_TCP_SYN | FW_TCP_ACK), FW_TAKE);
    CHECK_EQ(tcp(HOST, CLIENT, 4000, FW_TCP_ACK), FW_TAKE);
    CHECK_EQ(tcp(HOST, CLIENT, 4000, FW_TCP_RST), FW_TAKE);
    CHECK_EQ(tcp(HOST, CLIENT, 4000, FW_TCP_FIN | FW_TCP_ACK), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT, 53, 5000), FW_SILENT);       // before it was asked
    CHECK_EQ(udp(CLIENT, HOST, 5000, 53), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT, 53, 5000), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT, 54, 5000), FW_SILENT);
    CHECK_EQ(udp(HOST, CLIENT, 53, 5001), FW_SILENT);
    CHECK_EQ(udp(SECOND, CLIENT, 53, 5000), FW_SILENT);
    CHECK_EQ(udp(HOST, OTHER, 53, 5000), FW_SILENT);
    CHECK_EQ(icmp(HOST, CLIENT, FW_ECHO_REPLY, 7), FW_SILENT);
    CHECK_EQ(icmp(CLIENT, HOST, FW_ECHO, 7), FW_TAKE);
    CHECK_EQ(icmp(HOST, CLIENT, FW_ECHO_REPLY, 7), FW_TAKE);
    CHECK_EQ(icmp(HOST, CLIENT, FW_ECHO_REPLY, 8), FW_SILENT);
}

TEST(the_lan_begins_nothing) {
    fresh(NULL);
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_SYN | FW_TCP_FIN), FW_SILENT);
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_SYN | FW_TCP_RST), FW_SILENT);
    CHECK_EQ(tcp(HOST, CLIENT, 22, 0), FW_SILENT);
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_FIN), FW_SILENT);
    CHECK_EQ(icmp(HOST, CLIENT, FW_ECHO, 7), FW_SILENT);
    CHECK_EQ(icmp(CLIENT, HOST, FW_ECHO, 7), FW_TAKE);
    CHECK_EQ(icmp(HOST, CLIENT, FW_ECHO, 7), FW_SILENT);    // the same id is no answer
    for (unsigned type = 0; type < 256; type++)
        if (type != FW_ECHO && type != FW_ECHO_REPLY) {
            CHECK_EQ(icmp(HOST, CLIENT, (uint8_t)type, 7), FW_SILENT);
            CHECK_EQ(icmp(CLIENT, HOST, (uint8_t)type, 7), FW_SILENT);
        }
    for (unsigned protocol = 0; protocol < 256; protocol++)
        if (protocol != FW_TCP && protocol != FW_UDP && protocol != FW_ICMP)
            CHECK_EQ(pass((fw_packet_t){.protocol = (uint8_t)protocol, .from = CLIENT, .to = HOST}), FW_SILENT);
}

TEST(errors) {
    static const uint8_t types[] = {FW_UNREACHABLE, FW_TIME_EXCEEDED};
    for (unsigned i = 0; i < 2; i++) {
        fresh(NULL);
        uint8_t t = types[i];
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_UDP, HOST, 5000, 53)), FW_SILENT);
        CHECK_EQ(udp(CLIENT, HOST, 5000, 53), FW_TAKE);
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_UDP, HOST, 5000, 53)), FW_TAKE);   // from a router on the way
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_UDP, HOST, 5000, 54)), FW_SILENT);
        CHECK_EQ(pass(error(SECOND, OTHER, t, FW_UDP, HOST, 5000, 53)), FW_SILENT);
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_ICMP, HOST, 7, 0)), FW_SILENT);
        CHECK_EQ(icmp(CLIENT, HOST, FW_ECHO, 7), FW_TAKE);
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_ICMP, HOST, 7, 0)), FW_TAKE);
        CHECK_EQ(pass(error(SECOND, CLIENT, t, FW_TCP, HOST, 4000, 22)), FW_TAKE);
        CHECK_EQ(pass(error(SECOND, CLIENT, t, 0, HOST, 4000, 22)), FW_SILENT);      // nothing that can be read
        fw_packet_t p = error(SECOND, CLIENT, t, FW_TCP, HOST, 4000, 22);
        p.quoted_from = OTHER;                              // about somebody else's packet
        CHECK_EQ(pass(p), FW_SILENT);
        // A client's own about an answer to it: its port is closed by now.
        CHECK_EQ(pass(error(CLIENT, HOST, t, FW_UDP, CLIENT, 53, 5000)), FW_TAKE);
    }
    fresh(NULL);
    static const uint8_t never[] = {4, 5, 12};              // quench, redirect, parameter problem
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(pass(error(HOST, CLIENT, never[i], FW_TCP, HOST, 4000, 22)), FW_SILENT);
}

TEST(rules) {
    fresh((const char *const[]){"allow tcp 22 from 10.0.0.9 to 192.168.7.10 on wifi", "allow ping to any on wifi",
                                "allow udp 5353 from 10.0.0.0/24 to 192.168.7.0/24", "drop tcp 25 to any on ap",
                                "reject any to 10.0.0.10", NULL});
    CHECK(tcp(HOST, CLIENT, 22, FW_TCP_SYN) == FW_TAKE && rule == 0);
    CHECK_EQ(tcp(CLIENT, HOST, 4000, FW_TCP_SYN | FW_TCP_ACK), FW_TAKE);
    CHECK_EQ(tcp(HOST, CLIENT, 23, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(tcp(SECOND, CLIENT, 22, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(tcp(HOST, OTHER, 22, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(icmp(SECOND, OTHER, FW_ECHO, 9), FW_TAKE);
    CHECK_EQ(icmp(OTHER, SECOND, FW_ECHO_REPLY, 9), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT, 5353, 5353), FW_TAKE);
    CHECK_EQ(udp(CLIENT, HOST, 5353, 5353), FW_TAKE);
    CHECK_EQ(tcp(CLIENT, HOST, 25, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(tcp(CLIENT, HOST, 25, FW_TCP_ACK), FW_TAKE);   // the rules are for openings
    CHECK_EQ(tcp(CLIENT, SECOND, 80, FW_TCP_SYN), FW_RESET);
    CHECK_EQ(udp(CLIENT, SECOND, 5000, 80), FW_PROHIBITED);
    CHECK_EQ(icmp(CLIENT, SECOND, FW_ECHO, 3), FW_PROHIBITED);
    CHECK_EQ(tcp(CLIENT, SECOND, 80, FW_TCP_SYN | FW_TCP_RST), FW_SILENT);
    CHECK_EQ(udp(SECOND, CLIENT, 80, 5000), FW_SILENT);     // what was refused has no answer
    unsigned n = 0;
    while (n < 100 && udp(CLIENT, SECOND, 5000, 80) == FW_PROHIBITED)
        n++;
    CHECK(n < FW_REFUSALS_PER_S);
    CHECK_EQ(udp(CLIENT, SECOND, 5000, 80), FW_LIMITED);
}

// The two kinds of rules don't mix: neither opens or closes what the other is about.
TEST(rules_about_the_board) {
    fresh((const char *const[]){"allow any", "drop any on ap", NULL});
    set.open[FW_WIFI] = set.open[FW_AP] = true;
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_SYN), FW_SILENT);
    CHECK_EQ(tcp(CLIENT, HOST, 22, FW_TCP_SYN), FW_TAKE);
    fresh((const char *const[]){"allow any to any", NULL});
    const fw_packet_t syn = {.interface = FW_WIFI, .protocol = FW_TCP, .from = HOST, .to = CLIENT, .to_port = 22,
                             .tcp_flags = FW_TCP_SYN};
    CHECK_EQ(fw_judge(&set, &syn, &rule), FW_DROP);
    CHECK_EQ(tcp(HOST, CLIENT, 22, FW_TCP_SYN), FW_TAKE);
}

TEST(time_to_live) {
    fresh(NULL);
    fw_packet_t p = {.protocol = FW_TCP, .from = CLIENT, .to = HOST, .to_port = 22, .tcp_flags = FW_TCP_SYN,
                     .interface = FW_AP, .passes = true};
    CHECK_EQ(fw_pass(&set, &flows, &limit[FW_AP], &p, now, &rule), FW_SILENT);
    unsigned n = 0;
    p.ttl = 1;                                              // lwIP answers those: not without end
    while (n < 100 && pass(p) == FW_TAKE)
        n++;
    CHECK_EQ(n, FW_REFUSALS_PER_S);
    CHECK_EQ(pass(p), FW_LIMITED);
    p.ttl = 2;
    CHECK_EQ(pass(p), FW_TAKE);
    p = (fw_packet_t){.protocol = FW_UDP, .from = CLIENT, .to = HOST, .from_port = 5, .to_port = 6, .ttl = 1};
    now += 1000;
    CHECK_EQ(pass(p), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT, 6, 5), FW_SILENT);           // it never got there
}

TEST(how_long_an_answer_may_take) {
    fresh(NULL);
    now = 0xffffff00u;                                      // over the clock's wrap
    CHECK_EQ(udp(CLIENT, HOST, 5000, 53), FW_TAKE);
    now += FW_FLOW_MS - 1;
    CHECK_EQ(udp(HOST, CLIENT, 53, 5000), FW_TAKE);
    now += FW_FLOW_MS - 1;
    CHECK_EQ(udp(HOST, CLIENT, 53, 5000), FW_TAKE);         // the last answer counts too
    now += FW_FLOW_MS;
    CHECK_EQ(udp(HOST, CLIENT, 53, 5000), FW_SILENT);
}

TEST(one_client_leaves_room_for_the_others) {
    fresh(NULL);
    for (unsigned c = 0; c < 2; c++, now++)
        CHECK_EQ(udp(OTHER + c, HOST, 5000, 53), FW_TAKE);
    for (unsigned i = 0; i < 1000; i++, now++)
        CHECK_EQ(udp(CLIENT, HOST, 6000 + i, 53), FW_TAKE);
    for (unsigned c = 0; c < 2; c++)
        CHECK_EQ(udp(HOST, OTHER + c, 53, 5000), FW_TAKE);
    unsigned n = 0;
    for (unsigned i = 0; i < 1000; i++)
        n += udp(HOST, CLIENT, 53, 6000 + i) == FW_TAKE;
    CHECK_EQ(n, FW_FLOWS_EACH);
    CHECK_EQ(udp(HOST, CLIENT, 53, 6999), FW_TAKE);         // the newest
    for (unsigned c = 0; c < 100; c++, now++)               // more hosts than there is room
        CHECK_EQ(udp(CLIENT + 10 + c, HOST, 5000, 53), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT + 109, 53, 5000), FW_TAKE);
    CHECK_EQ(udp(HOST, CLIENT + 10, 53, 5000), FW_SILENT);
}

TEST(saved_and_in_order) {
    static const char *const text[] = {"allow tcp 22 from 10.0.0.9 to 192.168.7.10 on wifi",
                                       "reject any from any to 10.0.0.0/8 on ap", "drop ping from any to any on any"};
    fw_rule_t r;
    fw_set_t s = {0}, back = {.open = {true}};
    uint8_t all[3 * FW_PASS_LEN];
    for (unsigned i = 0; i < 3; i++) {
        char shown[FW_RULE_TEXT];
        CHECK(!fw_rule_parse(&r, text[i]));
        fw_rule_text(&r, shown);
        CHECK(!strcmp(shown, text[i]));
        CHECK_EQ(fw_rule_put(&s, &r, 0), i ? 1 : 0);        // never before one about the board
        if (!i) {
            CHECK(!fw_rule_parse(&r, "allow ssh"));
            CHECK_EQ(fw_rule_put(&s, &r, 1), 0);
        }
    }
    CHECK(s.rules == 4 && !s.rule[0].passes && s.rule[1].passes && s.rule[3].number == 22);
    for (unsigned i = 0; i < 3; i++)
        fw_pass_save(&s.rule[1 + i], all + i * FW_PASS_LEN);
    back.rules = 1;
    back.rule[0] = s.rule[0];
    CHECK(fw_pass_load(&back, all, sizeof(all)) && back.rules == 4 && back.open[0]);
    for (unsigned i = 0; i < 3; i++) {
        uint8_t one[FW_PASS_LEN];
        fw_pass_save(&back.rule[1 + i], one);
        CHECK(!memcmp(one, all + i * FW_PASS_LEN, sizeof(one)) && back.rule[1 + i].passes);
    }
    static const struct {
        uint8_t at, is;
    } bad[] = {{0, 3}, {1, FW_SSH}, {1, FW_DNS}, {1, FW_ICMP_ANY}, {16, 33}, {15, 1}, {9, 7}, {11, 1}};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint8_t b[FW_PASS_LEN];
        fw_pass_save(&s.rule[2], b);                        // any, to a network
        b[bad[i].at] = bad[i].is;
        back = (fw_set_t){.open = {true}};
        CHECK(!fw_pass_load(&back, b, sizeof(b)) && !back.rules && !back.open[0]);
    }
    back = (fw_set_t){.open = {true}, .rules = FW_RULES};
    CHECK(fw_pass_load(&back, all, sizeof(all)) && back.rules == FW_RULES + 3 && back.open[0]);     // a room of their own
    uint8_t many[(FW_PASS_RULES + 1) * FW_PASS_LEN];
    for (unsigned i = 0; i <= FW_PASS_RULES; i++)
        memcpy(many + i * FW_PASS_LEN, all + 2 * FW_PASS_LEN, FW_PASS_LEN);       // the one for tcp 22
    back = (fw_set_t){.rules = FW_RULES};
    CHECK(fw_pass_load(&back, many, FW_PASS_RULES * FW_PASS_LEN) && fw_rules_full(&back, &back.rule[0]) &&
          fw_rules_full(&back, &back.rule[FW_RULES]));
    int by;                                                 // the last one counts too
    back.rule[FW_RULES + FW_PASS_RULES - 1].number = 99;
    const fw_packet_t syn = {.interface = FW_WIFI, .protocol = FW_TCP, .from = HOST, .to = CLIENT, .to_port = 99,
                             .tcp_flags = FW_TCP_SYN, .passes = true, .ttl = 9};
    CHECK(fw_judge(&back, &syn, &by) == FW_ALLOW && by == FW_RULES + FW_PASS_RULES - 1);
    back = (fw_set_t){.open = {true}};
    CHECK(!fw_pass_load(&back, many, sizeof(many)) && !back.open[0]);
    CHECK(!fw_pass_load(&back, all, sizeof(all) - 1));
    static const char *const wrong[] = {"allow ssh to any", "allow http to 10.0.0.1", "allow dns to any", "allow icmp to any",
                                        "allow proto 47 to any", "allow tcp to", "allow tcp to nowhere",
                                        "allow tcp on ap to any", "allow tcp to any from any", "allow icmp 3 to any"};
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++)
        CHECK(fw_rule_parse(&r, wrong[i]) != NULL);
}

TEST_MAIN(RUN(clients_begin_and_the_lan_answers); RUN(the_lan_begins_nothing); RUN(errors); RUN(rules);
          RUN(rules_about_the_board); RUN(time_to_live); RUN(how_long_an_answer_may_take);
          RUN(one_client_leaves_room_for_the_others); RUN(saved_and_in_order);)
