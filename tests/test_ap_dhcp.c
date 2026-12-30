// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DHCP and DNS servers' sockets on the board's own network (src/net/ap_dhcp.c, ap_dns.c) over the real lwIP and filter:
// whole frames in, whole frames out. What they say has tests of its own (test_dhcpd.c, test_dnsd.c).

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "core/loopwake.h"
#include "lwip/dns.h"
#include "net/dns_servers.h"
#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/udp.h"
#include "net/ap_dhcp.h"
#include "net/ap_dns.h"
#include "net/fw_in.h"
#include "net/route_out.h"
#include "net/wifi.h"
#include "netif/ethernet.h"
#include "test.h"

static u32_t now_ms = 5000;
u32_t sys_now(void) { return now_ms; }
sys_prot_t sys_arch_protect(void) { return 0; }
void sys_arch_unprotect(sys_prot_t p) { (void)p; }
void sos_sntp_set_time(unsigned int sec, unsigned int us) { (void)sec, (void)us; }
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) { *sec = *us = 0; }
unsigned int sos_net_rand(void) { return (unsigned int)rand(); }
unsigned int sos_tcp_isn(unsigned int a, unsigned short b, unsigned int c, unsigned short d) {
    return a ^ b ^ c ^ d;
}
static unsigned wakes;
void loop_wake(uint32_t why) { wakes += why == WAKE_NET; }

static struct netif wifi, ap;
static uint8_t sent[600];                   // the last frame on `ap`
static unsigned sent_n, sent_len, other_n;
static uint8_t lan[4][700];                 // the last ones on the joined network
static unsigned lan_len;

static err_t out(struct netif *n, struct pbuf *p) {
    if (n != &ap) {
        lan_len = pbuf_copy_partial(p, lan[other_n++ % 4], sizeof(lan[0]), 0);
        return ERR_OK;
    }
    sent_n++;
    sent_len = pbuf_copy_partial(p, sent, sizeof(sent), 0);
    return ERR_OK;
}

static err_t up(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = out;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->hwaddr[0] = 2, n->hwaddr[5] = 0xaa;
    n->name[0] = 'w', n->name[1] = n == &ap ? '1' : '0';
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

static fw_set_t rules;
static void allow_dhcp(bool yes) {
    memset(&rules, 0, sizeof(rules));       // closed everywhere
    rules.rules = yes;
    if (yes)
        CHECK(!fw_rule_parse(&rules.rule[0], "allow dhcp on ap"));
    fw_in_use(&rules);
}

static uint8_t frame[700];
static size_t frame_len;

// A DHCP message of a client, as a frame from `eth` with `chaddr` in it.
static void message(uint8_t type, uint8_t client, uint8_t chaddr, uint32_t address) {
    memset(frame, 0, sizeof(frame));
    memset(frame, 0xff, 6);
    frame[6] = 2, frame[11] = client;
    frame[12] = 8;
    uint8_t *ip = frame + 14, *udp = ip + 20, *m = udp + 8;
    m[0] = 1, m[1] = 1, m[2] = 6;
    m[28] = 2, m[33] = chaddr;
    memcpy(m + 236, "\x63\x82\x53\x63\x35\x01", 6);
    m[242] = type;
    size_t n = 243;
    if (address) {
        const uint8_t o[6] = {50, 4, (uint8_t)(address >> 24), (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)address};
        memcpy(m + n, o, 6), n += 6;
    }
    memcpy(m + n, "\x0c\x01" "a\xff", 4), n += 4;
    udp[1] = 68, udp[3] = 67;
    udp[4] = (uint8_t)((n + 8) >> 8), udp[5] = (uint8_t)(n + 8);
    ip[0] = 0x45, ip[2] = (uint8_t)((n + 28) >> 8), ip[3] = (uint8_t)(n + 28), ip[8] = 64, ip[9] = 17;
    memset(ip + 16, 0xff, 4);
    u16_t c = inet_chksum(ip, 20);
    memcpy(ip + 10, &c, 2);
    frame_len = 42 + n;
}

static void arrives(struct netif *n) {
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)frame_len, PBUF_POOL);
    pbuf_take(p, frame, (u16_t)frame_len);
    if (n->input(p, n) != ERR_OK)
        pbuf_free(p);
}

static const uint8_t clients[2][6] = {{2, 0, 0, 0, 0, 1}, {2, 0, 0, 0, 0, 2}};

static const char *domain = "home.arpa";
static bool routes;

static void start(void) {
    ap_dhcp_close();
    sent_n = other_n = wakes = 0;
    allow_dhcp(true);
    CHECK(ap_dhcp_alloc());
    CHECK(ap_dhcp_open(&ap, 10, "sos", domain, routes));
}

static uint32_t yours(void) {
    const uint8_t *y = sent + 42 + 16;
    return (uint32_t)y[0] << 24 | (uint32_t)y[1] << 16 | (uint32_t)y[2] << 8 | y[3];
}

TEST(a_known_client_is_answered_at_once) {
    start();
    ap_dhcp_clients(clients, 1);
    message(1, 1, 1, 0);
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
    CHECK(!ap_dhcp_waits() && !wakes);
    CHECK_EQ(sent_len, 42 + DHCPD_ANSWER);
    static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(!memcmp(sent, all, 6) && !memcmp(sent + 30, all, 4));             // to everybody
    CHECK(!memcmp(sent + 26, "\xc0\xa8\x04\x01", 4) && sent[35] == 67 && sent[37] == 68);
    CHECK_EQ(yours(), 0xc0a8040au);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    CHECK_EQ(sent_n, 2);
    ap_dhcp_news_t x;
    CHECK(wakes == 1 && ap_dhcp_news(&x) && x.what == DHCPD_NEW && !strcmp(x.lease.name, "a"));
    CHECK(!ap_dhcp_news(&x));
    dhcpd_lease_t l;
    CHECK(ap_dhcp_lease(clients[0], &l) && l.address == 0xc0a8040au && !ap_dhcp_lease(clients[1], &l));
    CHECK_EQ(other_n, 0);
}

TEST(a_new_one_waits_for_the_list) {
    start();
    ap_dhcp_clients(clients, 1);
    message(1, 2, 2, 0);
    arrives(&ap);
    CHECK(sent_n == 0 && ap_dhcp_waits() && wakes == 1);
    message(1, 3, 3, 0);
    arrives(&ap);                                       // one at a time
    CHECK_EQ(wakes, 1);
    message(1, 1, 1, 0);
    arrives(&ap);                                       // the known one isn't held up
    CHECK_EQ(sent_n, 1);
    ap_dhcp_clients(clients, 2);
    CHECK(sent_n == 2 && !ap_dhcp_waits() && sent[42 + 33] == 2);
    message(1, 3, 3, 0);
    arrives(&ap);
    ap_dhcp_clients(clients, 2);                        // the chip doesn't have it either
    CHECK(sent_n == 2 && !ap_dhcp_waits());
    message(1, 3, 3, 0);
    arrives(&ap);
    ap_dhcp_close();                                    // what waited is freed
}

TEST(who_gets_nothing) {
    start();
    ap_dhcp_clients(clients, 2);
    message(1, 1, 2, 0);                                // in another's name
    arrives(&ap);
    CHECK_EQ(sent_n, 0);
    message(1, 1, 1, 0);
    arrives(&wifi);                                     // from the network it has joined
    CHECK(sent_n == 0 && other_n == 0);
    frame[14 + 6] = 0x20;                               // a first fragment
    memset(frame + 24, 0, 2);
    u16_t c = inet_chksum(frame + 14, 20);
    memcpy(frame + 24, &c, 2);
    arrives(&ap);
    CHECK_EQ(sent_n, 0);
    allow_dhcp(false);
    message(1, 1, 1, 0);
    arrives(&ap);
    CHECK_EQ(sent_n, 0);
    allow_dhcp(true);
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
    ap_dhcp_close();
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
}

TEST(a_client_that_left) {
    start();
    ap_dhcp_clients(clients, 2);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    dhcpd_lease_t l;
    for (unsigned s = 0; s <= 60; s += 30, now_ms += 30000) {
        CHECK(ap_dhcp_lease(clients[0], &l));
        ap_dhcp_clients(clients + 1, 1);
    }
    CHECK(!ap_dhcp_lease(clients[0], &l));
    now_ms = 0xffffff00u;                               // the clock's wrap
    ap_dhcp_clients(clients, 1);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    now_ms = 2000;
    CHECK(ap_dhcp_lease(clients[0], &l));
}

// client 1 is at 192.168.4.10.
static void arp_reply(void) {
    memset(frame, 0, sizeof(frame));
    memcpy(frame, ap.hwaddr, 6);
    memcpy(frame + 6, clients[0], 6);
    memcpy(frame + 12, "\x08\x06\x00\x01\x08\x00\x06\x04\x00\x02", 10);
    memcpy(frame + 22, clients[0], 6);
    memcpy(frame + 28, "\xc0\xa8\x04\x0a", 4);
    memcpy(frame + 32, ap.hwaddr, 6);
    memcpy(frame + 38, "\xc0\xa8\x04\x01", 4);
    frame_len = 60;
    arrives(&ap);
}

TEST(a_renewal_is_answered_to_the_client_alone) {
    start();
    ap_dhcp_clients(clients, 1);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
    message(3, 1, 1, 0);
    memcpy(frame + 42 + 12, "\xc0\xa8\x04\x0a", 4);      // ciaddr
    arrives(&ap);
    CHECK(sent_n == 2 && sent[12] == 8 && sent[13] == 6);   // ARP: who has it?
    arp_reply();
    CHECK(sent_n == 3 && !memcmp(sent, clients[0], 6) && !memcmp(sent + 30, "\xc0\xa8\x04\x0a", 4));
    CHECK(sent[37] == 68 && sent[42 + 242] == 5 && yours() == 0xc0a8040au);
}

TEST(the_log_is_not_flooded) {
    start();
    ap_dhcp_clients(clients, 1);
    ap_dhcp_news_t x;
    unsigned lines = 0;
    for (unsigned i = 0; i < 100; i++) {                // from one address to another and back
        message(3, 1, 1, 0xc0a8040au + i % 2);
        arrives(&ap);
        while (ap_dhcp_news(&x))
            lines += x.what == DHCPD_NEW;
    }
    CHECK_EQ(lines, 20);
    now_ms += 60000;
    CHECK(ap_dhcp_news(&x) && x.what == DHCPD_NOTHING && x.missed == 80);
    CHECK(!ap_dhcp_news(&x));
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    CHECK(ap_dhcp_news(&x) && x.what == DHCPD_NEW);
}

static void answered(const char *name, const ip_addr_t *a, void *arg) { (void)name, (void)a, (void)arg; }

static err_t own(const char *name, uint32_t *is) {
    ip_addr_t a = {0};
    err_t e = dns_gethostbyname(name, &a, answered, NULL);
    *is = lwip_ntohl(ip_addr_get_ip4_u32(&a));
    return e;
}

// client 1, at 192.168.4.10 and named "a", asks the board at `to` about its name.
static void asks(uint8_t to) {
    memset(frame, 0, sizeof(frame));
    memcpy(frame, ap.hwaddr, 6);
    memcpy(frame + 6, clients[0], 6);
    frame[12] = 8;
    uint8_t *ip = frame + 14;
    static const uint8_t q[] = "\x12\x34\1\0\0\1\0\0\0\0\0\0\1A\4home\4arpa\0\0\1\0\1";
    size_t n = sizeof(q) - 1;
    ip[0] = 0x45, ip[3] = (uint8_t)(28 + n), ip[8] = 64, ip[9] = 17;
    memcpy(ip + 12, "\xc0\xa8\x04\x0a\xc0\xa8\x04", 7);
    ip[19] = to;
    u16_t c = inet_chksum(ip, 20);
    memcpy(ip + 10, &c, 2);
    ip[20] = 0xc0, ip[23] = 53, ip[25] = (uint8_t)(8 + n);
    memcpy(ip + 28, q, n);
    frame_len = 42 + n;
}

TEST(names_of_another_domain) {
    domain = "bench.lan";
    start();
    domain = "home.arpa";
    CHECK(ap_dns_open(&ap, routes));
    ap_dhcp_clients(clients, 1);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    uint32_t is;
    CHECK(own("a.bench.lan", &is) == ERR_OK && is == 0xc0a8040au);
    CHECK(own("sos.Bench.lan", &is) == ERR_OK && is == 0xc0a80401u);
    CHECK_EQ(own("a.home.arpa", &is), ERR_VAL);
    ap_dns_close();
}

// --- forwarding ---------------------------------------------------------------------------------

// A frame with a UDP datagram of n bytes.
static void datagram(const struct netif *n, const uint8_t mac[6], uint32_t from, uint32_t to, unsigned from_port,
                     unsigned to_port, const void *data, size_t len) {
    memset(frame, 0, sizeof(frame));
    memcpy(frame, n->hwaddr, 6);
    memcpy(frame + 6, mac, 6);
    frame[12] = 8;
    uint8_t *ip = frame + 14;
    ip[0] = 0x45, ip[2] = (uint8_t)((len + 28) >> 8), ip[3] = (uint8_t)(len + 28), ip[8] = 64, ip[9] = 17;
    for (int i = 0; i < 4; i++)
        ip[12 + i] = (uint8_t)(from >> (24 - 8 * i)), ip[16 + i] = (uint8_t)(to >> (24 - 8 * i));
    u16_t c = inet_chksum(ip, 20);
    memcpy(ip + 10, &c, 2);
    ip[20] = (uint8_t)(from_port >> 8), ip[21] = (uint8_t)from_port, ip[22] = (uint8_t)(to_port >> 8), ip[23] = (uint8_t)to_port;
    ip[24] = (uint8_t)((len + 8) >> 8), ip[25] = (uint8_t)(len + 8);
    memcpy(ip + 28, data, len);
    frame_len = 42 + len;
}

// Who asked has `ip` at mac, on n.
static void arp_from(struct netif *n, const uint8_t mac[6], uint32_t ip) {
    memset(frame, 0, sizeof(frame));
    memcpy(frame, n->hwaddr, 6);
    memcpy(frame + 6, mac, 6);
    memcpy(frame + 12, "\x08\x06\x00\x01\x08\x00\x06\x04\x00\x02", 10);
    memcpy(frame + 22, mac, 6);
    memcpy(frame + 32, n->hwaddr, 6);
    memcpy(frame + 38, netif_ip4_addr(n), 4);
    for (int i = 0; i < 4; i++)
        frame[28 + i] = (uint8_t)(ip >> (24 - 8 * i));
    frame_len = 60;
    arrives(n);
}

#define CLIENT  0xc0a8040au
#define SERVER  0x0a000035u                 // 10.0.0.53, and .54
static const uint8_t host[6] = {2, 0, 0, 0, 1, 1}, host2[6] = {2, 0, 0, 0, 1, 2};

static void with_dns_rule(void) {
    allow_dhcp(true);
    rules.rules = 2;
    CHECK(!fw_rule_parse(&rules.rule[1], "allow dns on ap"));
    fw_in_use(&rules);
}

static void forwarding(void) {
    ap_dns_close();
    routes = true;
    start();
    CHECK(ap_dns_open(&ap, routes));
    routes = false;
    with_dns_rule();
    fw_in_forward(true);
    ip4_addr_t s[DNS_MAX_SERVERS] = {{lwip_htonl(SERVER)}, {lwip_htonl(SERVER + 1)}};
    dns_servers_fixed(s);
    arp_from(&ap, clients[0], CLIENT);
    sent_n = other_n = 0;
}

static const uint8_t question[] = "\x12\x34\1\0\0\1\0\0\0\0\0\0\3www\7example\3org\0\0\1\0\1";
#define ASKS(id, port) do {                                                                     \
        uint8_t q_[sizeof(question) - 1];                                                       \
        memcpy(q_, question, sizeof(q_));                                                       \
        q_[1] = (uint8_t)(id);                                                                  \
        datagram(&ap, clients[0], CLIENT, 0xc0a80401u, port, 53, q_, sizeof(q_));               \
        arrives(&ap);                                                                           \
    } while (0)

// The server's answer to the question that went out as frame k; code: DNS's; id_off: a wrong id.
static unsigned answer_port = 53, answer_name;
static void answers(unsigned k, uint32_t from, unsigned code, unsigned id_off) {
    uint8_t a[400] = {0};
    const uint8_t *q = lan[k] + 42;
    memcpy(a, q, sizeof(question) - 1);
    a[1] = (uint8_t)(a[1] + id_off);
    a[14] = (uint8_t)(a[14] + answer_name);
    a[2] = 0x81, a[3] = (uint8_t)(0x80 | code);
    memset(a + sizeof(question) - 1, 0x5a, sizeof(a) - sizeof(question) + 1);
    datagram(&wifi, from == SERVER ? host : host2, from, 0x0a000001u, answer_port, (unsigned)(lan[k][34] << 8 | lan[k][35]), a, sizeof(a));
    arrives(&wifi);
}

TEST(questions_passed_on) {
    forwarding();
    CHECK(dhcpd_of(ap_dhcp_table(&(uint32_t){0}), 1, clients[0]) == NULL && ap_dhcp_table(&(uint32_t){0})->routes);
    ASKS(1, 5000);
    CHECK(other_n == 2 && lan[0][12] == 8 && lan[0][13] == 6);      // ARP: each server is asked for
    arp_from(&wifi, host, SERVER);
    arp_from(&wifi, host2, SERVER + 1);
    CHECK_EQ(other_n, 4);                                           // and the question went to both
    CHECK_EQ(sent_n, 0);
    unsigned first = 2;
    CHECK(!memcmp(lan[first] + 30, "\x0a\0\0\x35", 4) && !memcmp(lan[3] + 30, "\x0a\0\0\x36", 4));
    CHECK(lan[2][37] == 53 && !memcmp(lan[2] + 26, "\x0a\0\0\1", 4));     // from the board
    CHECK(!memcmp(lan[2] + 44, question + 2, sizeof(question) - 3) && !memcmp(lan[2] + 42, lan[3] + 42, 2));
    answers(2, SERVER, 0, 1);                                       // another's
    answers(2, SERVER + 7, 0, 0);                                   // a stranger
    answer_port = 54;
    answers(2, SERVER, 0, 0);
    answer_port = 53, answer_name = 1;
    answers(2, SERVER, 0, 0);                                       // to another question
    answer_name = 0;
    CHECK_EQ(sent_n, 0);
    answers(2, SERVER, 2, 0);                                       // it failed: the other may know
    CHECK_EQ(sent_n, 0);
    answers(2, SERVER, 0, 0);                                       // it had its turn
    CHECK_EQ(sent_n, 0);
    answers(2, SERVER + 1, 0, 0);
    CHECK(sent_n == 1 && sent_len == 42 + 400 && !memcmp(sent, clients[0], 6));
    CHECK(!memcmp(sent + 26, "\xc0\xa8\x04\x01\xc0\xa8\x04\x0a", 8) && sent[35] == 53 && sent[36] == 5000 >> 8);
    CHECK(sent[42] == 0x12 && sent[43] == 1 && sent[44] == 0x81 && sent[42 + 399] == 0x5a);
    answers(2, SERVER, 0, 0);                                       // once
    CHECK_EQ(sent_n, 1);
    ASKS(2, 5000);
    answers(1, SERVER, 5, 0);                                       // 4 and 5 are in places 0 and 1
    answers(1, SERVER + 1, 5, 0);                                   // both refuse: then that is the answer
    CHECK(sent_n == 2 && (sent[45] & 15) == 5 && sent[43] == 2);
    ASKS(3, 5000);
    answers(2, SERVER, 3, 0);                                       // no such name: an answer
    CHECK(sent_n == 3 && (sent[45] & 15) == 3);
    ASKS(4, 5000);
    now_ms += 5000;
    answers(0, SERVER, 0, 0);                                       // too late
    CHECK_EQ(sent_n, 3);
}

TEST(what_the_board_answers_itself) {
    forwarding();
    asks(1);                                                        // a.home.arpa: nobody has it
    arrives(&ap);
    CHECK(sent_n == 1 && (sent[45] & 15) == 3 && !other_n);
    uint8_t chaos[sizeof(question) - 1];
    memcpy(chaos, question, sizeof(chaos));
    chaos[sizeof(chaos) - 1] = 3;                                   // not about the internet: it stays here
    datagram(&ap, clients[0], CLIENT, 0xc0a80401u, 5000, 53, chaos, sizeof(chaos));
    arrives(&ap);
    CHECK(sent_n == 2 && (sent[45] & 15) == 5 && !other_n);
    sent_n = 1;
    ip4_addr_t none[DNS_MAX_SERVERS] = {{0}};
    dns_servers_fixed(none);
    ASKS(1, 5000);
    CHECK(sent_n == 2 && (sent[45] & 15) == 5 && !other_n);         // no server: refused, as without forwarding
    forwarding();
    route_table_t t = {.routes = 1, .fixed = {{.target = FW_WG}}};
    route_out_use(&t);                                              // all goes into a tunnel
    ASKS(1, 5000);
    CHECK(sent_n == 1 && (sent[45] & 15) == 5 && !other_n);
    route_out_use(&(route_table_t){0});
}

TEST(asked_again) {
    forwarding();
    ASKS(1, 5000);
    ASKS(1, 5000);                                                  // it waited a second
    CHECK(other_n == 4 && !memcmp(lan[0] + 34, lan[2] + 34, 2) && !memcmp(lan[0] + 42, lan[2] + 42, 2));
    answers(0, SERVER, 0, 0);
    CHECK(sent_n == 1 && sent[43] == 1);
    ASKS(1, 5000);
    CHECK(memcmp(lan[0] + 34, lan[2] + 34, 2) || memcmp(lan[0] + 42, lan[2] + 42, 2));      // that one is over
}

// A client says how long an answer may be (EDNS); no fragment would get to it.
TEST(how_long_an_answer_may_be) {
    static const uint8_t opt[] = {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0};    // 4096
    uint8_t q[sizeof(question) - 1 + sizeof(opt)];
    memcpy(q, question, sizeof(question) - 1);
    memcpy(q + sizeof(question) - 1, opt, sizeof(opt));
    q[11] = 1;
    forwarding();
    for (unsigned i = 0; i < 2; i++) {
        datagram(&ap, clients[0], CLIENT, 0xc0a80401u, 5000 + i, 53, q, sizeof(q));
        arrives(&ap);
        const uint8_t *o = lan[2 * i] + 42 + sizeof(question) - 1;
        CHECK(lan_len == 42 + sizeof(q) && !memcmp(o, opt, 3) && (o[3] << 8 | o[4]) == (i ? 512 : 1232));
        q[sizeof(question) - 1 + 3] = 2;
    }
}

TEST(not_without_forwarding) {
    forwarding();
    CHECK(ap_dns_open(&ap, false));
    with_dns_rule();
    ASKS(1, 5000);
    CHECK(sent_n == 1 && (sent[45] & 15) == 5 && !other_n);
}

// Who tries every address keeps only a few places of lwIP's table, and the known hosts stay in it.
TEST(a_scan) {
    forwarding();
    static const uint8_t data[600];
    for (unsigned i = 0; i < 60; i++, now_ms += 20) {
        datagram(&ap, clients[0], CLIENT, 0x0a000070u + i, 5000, 6000, data, i & 1 ? 600 : 100);
        arrives(&ap);
    }
    CHECK_EQ(other_n, 4);
    static const uint32_t known[] = {SERVER, SERVER + 1};
    for (unsigned i = 0; i < 2; i++) {
        datagram(&ap, clients[0], CLIENT, known[i], 5000, 6000, data, 600);
        arrives(&ap);
        CHECK(other_n == 5 + i && lan_len == 642);
    }
    now_ms += 5000;
    datagram(&ap, clients[0], CLIENT, 0x0a0000c8u, 5000, 6000, data, 100);
    arrives(&ap);
    CHECK_EQ(other_n, 7);                                           // and then others
}

TEST(many_questions) {
    forwarding();
    for (unsigned i = 0; i < 200; i++, now_ms += 5)
        ASKS(i, 5000 + i);
    CHECK(sent_n == 0 && other_n == 400);
    CHECK_EQ(lwip_stats.memp[MEMP_UDP_PCB]->used, 3);
    answers(2, SERVER, 0, 0);                                       // the last one's
    CHECK(sent_n == 1 && sent[43] == 199);
    forwarding();                                                   // one client leaves another's alone
    arp_from(&ap, clients[1], CLIENT + 1);
    uint8_t q[sizeof(question) - 1], its[2][700];
    memcpy(q, question, sizeof(q));
    q[1] = 77;
    datagram(&ap, clients[1], CLIENT + 1, 0xc0a80401u, 7000, 53, q, sizeof(q));
    arrives(&ap);
    memcpy(its, lan, sizeof(its));
    for (unsigned i = 0; i < 40; i++)
        ASKS(i, 5000 + i);
    memcpy(lan, its, sizeof(its));
    answers(0, SERVER, 0, 0);
    CHECK(sent_n == 1 && sent[43] == 77 && !memcmp(sent, clients[1], 6));
    ap_dns_close();
    CHECK_EQ(lwip_stats.memp[MEMP_UDP_PCB]->used, 1);
}

// A packet for another host whose hardware address isn't known: a small one waits, but not in the receive pool.
TEST(waiting_for_an_address) {
    forwarding();
    static const uint8_t data[600];
    datagram(&ap, clients[0], CLIENT, 0x0a000063u, 5000, 6000, data, 100);
    arrives(&ap);
    CHECK(other_n == 1 && lan[0][13] == 6);
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
    arp_from(&wifi, host, 0x0a000063u);
    CHECK(other_n == 2 && lan[1][13] == 0 && lan_len == 142 && !memcmp(lan[1], host, 6) && lan[1][22] == 63);
    datagram(&ap, clients[0], CLIENT, 0x0a000064u, 5000, 6000, data, 600);
    arrives(&ap);
    CHECK(other_n == 3 && lan[2][13] == 6);
    unsigned used = lwip_stats.mem.used;
    arp_from(&wifi, host2, 0x0a000064u);
    CHECK_EQ(other_n, 3);                                           // it is gone
    CHECK_EQ(lwip_stats.mem.used, used);
    datagram(&ap, clients[0], CLIENT, 0x0a000064u, 5000, 6000, data, 600);
    arrives(&ap);
    CHECK(other_n == 4 && lan_len == 642);
    datagram(&ap, clients[0], CLIENT, 0x08080808u, 5000, 6000, data, 600);      // no gateway: no route
    arrives(&ap);
    CHECK_EQ(other_n, 4);
}

static bool joined;
bool wifi_joined(void) { return joined; }

TEST(names) {
    start();
    uint32_t is;
    CHECK_EQ(own("sos", &is), ERR_VAL);                 // no server, and nobody else knows
    CHECK(ap_dns_open(&ap, routes));
    memset(&rules, 0, sizeof(rules));
    rules.rules = 2;
    CHECK(!fw_rule_parse(&rules.rule[0], "allow dhcp on ap") && !fw_rule_parse(&rules.rule[1], "allow dns on ap"));
    fw_in_use(&rules);
    ap_dhcp_clients(clients, 1);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    arp_reply();
    sent_n = 0;
    asks(1);
    arrives(&ap);
    CHECK(sent_n == 1 && !memcmp(sent, clients[0], 6) && !memcmp(sent + 26, "\xc0\xa8\x04\x01\xc0\xa8\x04\x0a", 8));
    CHECK(sent[35] == 53 && sent[36] == 0xc0 && sent[42] == 0x12 && sent[42 + 7] == 1 &&
          !memcmp(sent + sent_len - 4, "\xc0\xa8\x04\x0a", 4));
    asks(255);                                          // to everybody
    arrives(&ap);
    asks(1);
    arrives(&wifi);                                     // from the network it has joined
    CHECK(sent_n == 1 && other_n == 0);
    CHECK(own("a", &is) == ERR_OK && is == 0xc0a8040au);
    CHECK(own("SOS.home.arpa.", &is) == ERR_OK && is == 0xc0a80401u);
    CHECK_EQ(own("b", &is), ERR_VAL);
    joined = true;                                      // a bare name is that network's to answer
    CHECK_EQ(own("a", &is), ERR_VAL);
    CHECK_EQ(own("sos", &is), ERR_VAL);
    CHECK(own("a.home.arpa", &is) == ERR_OK && is == 0xc0a8040au);
    joined = false;                                     // lost: its address is still there
    CHECK(own("a", &is) == ERR_OK && is == 0xc0a8040au);
    allow_dhcp(true);                                   // no rule for dns now
    asks(1);
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
    ap_dns_close();
    CHECK_EQ(own("a", &is), ERR_VAL);
}

TEST(nothing_is_left_over) {
    fw_in_forward(false);
    mem_size_t before = lwip_stats.mem.used;
    for (unsigned i = 0; i < 50; i++) {
        start();
        CHECK(ap_dns_open(&ap, routes));
        message(1, 5, 5, 0);
        arrives(&ap);
    }
    ap_dns_close();
    ap_dhcp_close();
    CHECK_EQ(lwip_stats.memp[MEMP_UDP_PCB]->used, 0);
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
    CHECK_EQ(lwip_stats.mem.used, before);
}

static void networks(void) {
    lwip_init();
    ip4_addr_t a, mask, none = {0};
    IP4_ADDR(&a, 192, 168, 4, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    netif_add(&ap, &a, &mask, &none, NULL, up, ethernet_input);
    IP4_ADDR(&a, 10, 0, 0, 1);
    netif_add(&wifi, &a, &mask, &none, NULL, up, ethernet_input);
}

// The tables are there while the network is to run, and not from under an open server.
TEST(its_memory_comes_and_goes) {
    ap_dhcp_close();
    ap_dhcp_free();
    CHECK(!ap_dhcp_open(&ap, 10, "sos", domain, routes));
    ap_dhcp_news_t x;
    dhcpd_lease_t l;
    uint32_t now;
    CHECK(!ap_dhcp_news(&x) && !ap_dhcp_lease(clients[0], &l) && !ap_dhcp_table(&now) && !ap_dhcp_waits());
    ap_dhcp_clients(clients, 2);
    ap_dhcp_rename("other");
    start();
    CHECK(ap_dhcp_alloc());                 // the same again: what is in it stays
    ap_dhcp_clients(clients, 1);
    message(1, 1, 1, 0);
    arrives(&ap);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    ap_dhcp_free();
    CHECK(ap_dhcp_alloc() && ap_dhcp_lease(clients[0], &l) && ap_dhcp_news(&x) && x.what == DHCPD_NEW);
    start();                                // a new start knows nobody
    CHECK(!ap_dhcp_lease(clients[0], &l) && !ap_dhcp_news(&x));
    ap_dhcp_close();
    ap_dhcp_free();
}

// lwIP's heap is full: nobody is answered until there is room, but who leaves has left.
TEST(no_room_for_an_answer) {
    start();
    ap_dhcp_clients(clients, 2);
    message(1, 2, 2, 0);
    arrives(&ap);
    uint32_t has = yours();
    message(3, 2, 2, has);
    arrives(&ap);
    dhcpd_lease_t l;
    CHECK(ap_dhcp_lease(clients[1], &l) && sent_n == 2);
    sent_n = 0;
    struct pbuf *hold[64];
    unsigned n = 0;
    for (u16_t size = 1024; size >= 16; size /= 2)
        while (n < 64 && (hold[n] = pbuf_alloc(PBUF_RAW, size, PBUF_RAM)))
            n++;
    CHECK(n && n < 64);
    message(1, 1, 1, 0);
    arrives(&ap);
    message(7, 2, 2, has);                  // RELEASE, which is said once
    const uint8_t from[4] = {(uint8_t)(has >> 24), (uint8_t)(has >> 16), (uint8_t)(has >> 8), (uint8_t)has};
    memcpy(frame + 42 + 12, from, 4);       // ciaddr
    arrives(&ap);
    CHECK_EQ(sent_n, 0);
    CHECK(!ap_dhcp_lease(clients[1], &l) && !ap_dhcp_waits());
    while (n)
        pbuf_free(hold[--n]);
    message(1, 1, 1, 0);
    arrives(&ap);
    CHECK_EQ(sent_n, 1);
}

TEST_MAIN(networks(); RUN(a_known_client_is_answered_at_once); RUN(a_new_one_waits_for_the_list);
          RUN(who_gets_nothing); RUN(a_client_that_left); RUN(a_renewal_is_answered_to_the_client_alone);
          RUN(the_log_is_not_flooded); RUN(names); RUN(names_of_another_domain);
          RUN(questions_passed_on); RUN(what_the_board_answers_itself);
          RUN(many_questions); RUN(waiting_for_an_address); RUN(asked_again);
          RUN(how_long_an_answer_may_be); RUN(not_without_forwarding); RUN(a_scan); RUN(its_memory_comes_and_goes);
         RUN(no_room_for_an_answer); RUN(nothing_is_left_over);)
