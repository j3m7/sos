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

static err_t out(struct netif *n, struct pbuf *p) {
    if (n != &ap) {
        other_n++;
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

static void start(void) {
    ap_dhcp_close();
    sent_n = other_n = wakes = 0;
    allow_dhcp(true);
    CHECK(ap_dhcp_open(&ap, 10, "sos", domain));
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
    CHECK(ap_dns_open(&ap));
    ap_dhcp_clients(clients, 1);
    message(3, 1, 1, 0xc0a8040au);
    arrives(&ap);
    uint32_t is;
    CHECK(own("a.bench.lan", &is) == ERR_OK && is == 0xc0a8040au);
    CHECK(own("sos.Bench.lan", &is) == ERR_OK && is == 0xc0a80401u);
    CHECK_EQ(own("a.home.arpa", &is), ERR_VAL);
    ap_dns_close();
}

static bool joined;
bool wifi_joined(void) { return joined; }

TEST(names) {
    start();
    uint32_t is;
    CHECK_EQ(own("sos", &is), ERR_VAL);                 // no server, and nobody else knows
    CHECK(ap_dns_open(&ap));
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
    for (unsigned i = 0; i < 50; i++) {
        start();
        CHECK(ap_dns_open(&ap));
        message(1, 5, 5, 0);
        arrives(&ap);
    }
    ap_dns_close();
    ap_dhcp_close();
    CHECK_EQ(lwip_stats.memp[MEMP_UDP_PCB]->used, 0);
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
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

TEST_MAIN(networks(); RUN(a_known_client_is_answered_at_once); RUN(a_new_one_waits_for_the_list);
          RUN(who_gets_nothing); RUN(a_client_that_left); RUN(a_renewal_is_answered_to_the_client_alone);
          RUN(the_log_is_not_flooded); RUN(names); RUN(names_of_another_domain);
          RUN(nothing_is_left_over);)
