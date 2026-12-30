// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dns_wifi.c and src/net/dns_servers.c under the real lwIP from the SDK, built with
// config/lwipopts.h: lookups that go over Wi-Fi whatever the routes, and whose DNS servers lwIP asks.

#include <stdbool.h>
#include <string.h>

#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/sys.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "net/dns_msg.h"
#include "net/dns_servers.h"
#include "net/dns_wifi.h"
#include "net/route_out.h"
#include "fw_open.h"
#include "test.h"

static u32_t now_ms = 5000;
u32_t sys_now(void) {
    return now_ms;
}
sys_prot_t sys_arch_protect(void) {
    return 0;
}
void sys_arch_unprotect(sys_prot_t p) {
    (void)p;
}
void sos_sntp_set_time(unsigned int sec, unsigned int us) {
    (void)sec;
    (void)us;
}
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) {
    *sec = *us = 0;
}
unsigned int sos_net_rand(void) {
    return (unsigned int)rand();
}
unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port) {
    return local_ip ^ remote_ip ^ ((unsigned int)local_port << 16) ^ remote_port;
}

#define US   0xc0a80116u                    // 192.168.1.22
#define DNS1 0xc0a80101u
#define DNS2 0x08080808u

static struct netif wifi, wg;
static struct {
    int n, wg;
    uint32_t to;
    uint16_t port, id;
    char name[16];
} out;

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static err_t output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    uint8_t b[80] = {0};
    (void)to;
    if (n == &wg) {
        out.wg++;
        return ERR_OK;
    }
    pbuf_copy_partial(p, b, sizeof(b), 0);
    if (b[9] != 17)
        return ERR_OK;                      // "no such port", to a server that wasn't asked
    CHECK_EQ(b[23], 53);
    out.n++;
    out.to = get32(b + 16);
    out.port = (uint16_t)(b[20] << 8 | b[21]);
    out.id = (uint16_t)(b[28] << 8 | b[29]);
    memcpy(out.name, b + 41, b[40] < 15 ? b[40] : 15);      // its first label
    out.name[b[40] < 15 ? b[40] : 15] = 0;
    return ERR_OK;
}

static err_t link_out(struct netif *n, struct pbuf *p) {
    (void)n;
    (void)p;
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = output;
    n->linkoutput = link_out;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->flags = NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

static err_t wg_init(struct netif *n) {
    n->output = output;
    n->mtu = 1420;
    n->name[0] = 'w';
    n->name[1] = 'g';
    return ERR_OK;
}

static void routes(const char *a, const char *b) {
    const char *text[] = {a, b};
    route_table_t t = {0};
    for (unsigned i = 0; i < 2 && text[i]; i++) {
        route_t r;
        CHECK(!route_parse(&r, text[i]));
        CHECK(route_put(&t, &r));
    }
    route_out_use(&t);
    dns_servers_use();
}

static void lease(uint32_t a, uint32_t b) {
    ip4_addr_t s[2] = {{lwip_htonl(a)}, {lwip_htonl(b)}};
    sos_dhcp_dns(s, (unsigned)!!a + !!b);
}

static int calls;
static uint32_t found;
static void *found_arg;
static void answered(const char *name, const ip_addr_t *a, void *arg) {
    CHECK(strlen(name) > 0);
    calls++;
    found = a ? lwip_ntohl(ip_2_ip4(a)->addr) : 0;
    found_arg = arg;
}

static void pass(u32_t ms) {
    for (u32_t i = 0; i < ms; i += 50) {
        now_ms += 50;
        sys_check_timeouts();
    }
}

static void setup(void) {
    pass(20000);                            // whatever ran is over
    routes(NULL, NULL);
    netif_set_link_up(&wifi);
    dns_servers_fixed(NULL);
    lease(DNS1, DNS2);
    memset(&out, 0, sizeof(out));
    calls = 0;
    found = 0;
}

// A server's answer on interface n: code, and an address unless 0.
static void reply(struct netif *n, uint32_t from, uint16_t id, const char *name, unsigned code,
                  uint32_t address) {
    uint8_t b[28 + DNS_MSG_QUERY_MAX + 16] = {0};
    size_t q = dns_msg_query(b + 28, id, name), at = 28 + q;
    b[30] = 0x81;
    b[31] = (uint8_t)(0x80 | code);
    if (address) {
        const uint8_t r[] = {0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, (uint8_t)(address >> 24),
                             (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)address};
        b[35] = 1;
        memcpy(b + at, r, sizeof(r));
        at += sizeof(r);
    }
    b[0] = 0x45;
    b[3] = (uint8_t)at;
    b[8] = 64;
    b[9] = 17;
    const uint32_t src = lwip_htonl(from), dst = netif_ip4_addr(n)->addr;
    memcpy(b + 12, &src, 4);
    memcpy(b + 16, &dst, 4);
    u16_t c = inet_chksum(b, 20);
    memcpy(b + 10, &c, 2);
    b[21] = 53;
    b[22] = (uint8_t)(out.port >> 8);
    b[23] = (uint8_t)out.port;
    b[25] = (uint8_t)(at - 20);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)at, PBUF_RAM);
    pbuf_take(p, b, (u16_t)at);
    if (n->input(p, n) != ERR_OK)
        pbuf_free(p);
}

static uint32_t lwip_server(u8_t i) {
    return lwip_ntohl(ip_2_ip4(dns_getserver(i))->addr);
}

TEST(over_wifi_whatever_the_routes) {
    static const char *const elsewhere[][2] = {
        {NULL, NULL}, {"default wg", NULL}, {"default unreachable", NULL},
        {"0.0.0.0/1 wg", "128.0.0.0/1 wg"}, {"default wg", "8.0.0.0/8 wg"}};
    for (unsigned i = 0; i < 5; i++) {
        setup();
        lease(DNS2, 0);
        routes(elsewhere[i][0], elsewhere[i][1]);
        CHECK_EQ(dns_wifi_ask("time.example", answered, &calls), ERR_INPROGRESS);
        CHECK_EQ(calls, 0);
        pass(50);
        CHECK_EQ(out.n, 1);
        CHECK_EQ(out.to, DNS2);
        CHECK(out.port >= 49152);
        reply(&wifi, DNS2, out.id, "time.example", 0, 0xcb007107);
        CHECK_EQ(calls, 1);
        CHECK_EQ(found, 0xcb007107);
        CHECK(found_arg == &calls);
        pass(10000);
        CHECK_EQ(out.n, 1);
        CHECK_EQ(out.wg, 0);
        CHECK_EQ(calls, 1);
        CHECK(!udp_pcbs);
    }
}

TEST(tries) {
    setup();
    CHECK_EQ(dns_wifi_ask("time.example", answered, NULL), ERR_INPROGRESS);
    pass(50);
    CHECK_EQ(out.to, DNS1);
    // Not from the server asked, not with its id, not about that name, not over Wi-Fi.
    reply(&wifi, DNS2, out.id, "time.example", 0, 0xcb007107);
    reply(&wifi, DNS1, (uint16_t)(out.id + 1), "time.example", 0, 0xcb007107);
    reply(&wifi, DNS1, out.id, "tine.example", 0, 0xcb007107);
    reply(&wg, DNS1, out.id, "time.example", 0, 0xcb007107);
    CHECK_EQ(calls, 0);
    pass(1000);
    CHECK_EQ(out.n, 2);
    CHECK_EQ(out.to, DNS2);
    reply(&wifi, DNS2, out.id, "time.example", 2, 0);       // it can't say: the next one, at once
    CHECK_EQ(out.n, 3);
    CHECK_EQ(out.to, DNS1);
    CHECK_EQ(calls, 0);
    pass(2050);
    CHECK_EQ(out.n, 3);
    CHECK_EQ(calls, 1);
    CHECK_EQ(found, 0);
    setup();
    dns_wifi_ask("time.example", answered, NULL);
    pass(50);
    reply(&wifi, DNS1, out.id, "time.example", 3, 0);       // no such name: that's the answer
    CHECK_EQ(calls, 1);
    CHECK_EQ(found, 0);
    CHECK(!udp_pcbs);
}

TEST(one_after_the_other) {
    setup();
    int a, b, c;
    CHECK_EQ(dns_wifi_ask("one.example", answered, &a), ERR_INPROGRESS);
    CHECK_EQ(dns_wifi_ask("two.example", answered, &b), ERR_INPROGRESS);
    CHECK_EQ(dns_wifi_ask("three.example", answered, &c), ERR_INPROGRESS);
    CHECK_EQ(dns_wifi_ask("four.example", answered, NULL), ERR_MEM);
    pass(50);
    CHECK_EQ(out.n, 1);
    CHECK(!strcmp(out.name, "one"));
    reply(&wifi, out.to, out.id, "one.example", 0, 0x01010101);
    CHECK(found_arg == &a);
    pass(50);
    CHECK_EQ(out.n, 2);
    CHECK(!strcmp(out.name, "two"));
    netif_set_link_down(&wifi);
    pass(1100);
    CHECK_EQ(calls, 3);                     // no Wi-Fi: both end, neither is asked
    CHECK_EQ(out.n, 2);
    CHECK_EQ(found, 0);
    CHECK_EQ(dns_wifi_ask("five.example", answered, NULL), ERR_RTE);
    setup();
    CHECK_EQ(dns_wifi_ask("", answered, NULL), ERR_ARG);
    dns_servers_fixed((ip4_addr_t[DNS_MAX_SERVERS]){{0}});
    CHECK_EQ(dns_wifi_ask("five.example", answered, NULL), ERR_RTE);
    CHECK_EQ(calls, 0);
}

static void asks_again(const char *name, const ip_addr_t *a, void *arg) {
    CHECK(!strcmp(name, "one.example"));
    answered(name, a, arg);
    CHECK_EQ(dns_wifi_ask("again.example", answered, NULL), ERR_INPROGRESS);
}

// Asked from in an answer: behind who waits already, and without one too.
TEST(asked_from_in_an_answer) {
    for (int others = 0; others < 2; others++) {
        setup();
        CHECK_EQ(dns_wifi_ask("one.example", asks_again, NULL), ERR_INPROGRESS);
        if (others)
            CHECK_EQ(dns_wifi_ask("two.example", answered, NULL), ERR_INPROGRESS);
        pass(50);
        reply(&wifi, out.to, out.id, "one.example", 0, 0x01010101);
        CHECK_EQ(calls, 1);
        pass(50);
        if (others) {
            CHECK(!strcmp(out.name, "two"));
            reply(&wifi, out.to, out.id, "two.example", 0, 0x02020202);
            pass(50);
        }
        CHECK(!strcmp(out.name, "again"));
        reply(&wifi, out.to, out.id, "again.example", 0, 0x03030303);
        CHECK_EQ(calls, 2 + others);
        CHECK_EQ(found, 0x03030303);
        pass(3000);
        CHECK_EQ(out.n, 2 + others);
    }
}

static err_t third;
static void asks_a_fourth(const char *name, const ip_addr_t *a, void *arg) {
    answered(name, a, arg);
    third = dns_wifi_ask("four.example", answered, NULL);
}

// The one that is answered still has its place while its callback runs.
TEST(no_place_from_in_an_answer) {
    setup();
    CHECK_EQ(dns_wifi_ask("one.example", asks_a_fourth, NULL), ERR_INPROGRESS);
    CHECK_EQ(dns_wifi_ask("two.example", answered, NULL), ERR_INPROGRESS);
    CHECK_EQ(dns_wifi_ask("three.example", answered, NULL), ERR_INPROGRESS);
    pass(50);
    reply(&wifi, out.to, out.id, "one.example", 0, 0x01010101);
    CHECK_EQ(third, ERR_MEM);
    pass(50);
    CHECK(!strcmp(out.name, "two"));
    CHECK_EQ(dns_wifi_ask("four.example", answered, NULL), ERR_INPROGRESS);
}

TEST(whose_servers) {
    setup();
    CHECK_EQ(lwip_server(0), DNS1);
    CHECK_EQ(lwip_server(1), DNS2);
    routes("default wg", NULL);             // it has none yet
    CHECK_EQ(lwip_server(0), 0);
    lease(DNS2, 0);                         // a renewal doesn't put the LAN's back
    CHECK_EQ(lwip_server(0), 0);
    ip4_addr_t w[DNS_MAX_SERVERS];
    CHECK_EQ(dns_servers_wifi(w), 1);
    CHECK_EQ(w[0].addr, lwip_htonl(DNS2));
    dns_servers_tunnel((ip4_addr_t[DNS_MAX_SERVERS]){{lwip_htonl(0xc0a80109)}});
    CHECK_EQ(lwip_server(0), 0xc0a80109);
    CHECK_EQ(route_out_find(0xc0a80109).interface, FW_WG);      // though Wi-Fi's subnet has it
    lease(DNS2, 0);
    CHECK_EQ(lwip_server(0), 0xc0a80109);
    routes("default 192.168.1.2", NULL);    // another gateway, still Wi-Fi
    CHECK_EQ(lwip_server(0), DNS2);
    CHECK_EQ(lwip_server(1), 0);
    CHECK_EQ(route_out_find(0xc0a80109).interface, FW_WIFI);
    dns_servers_tunnel(NULL);
    routes("0.0.0.0/1 wg", NULL);           // only half
    CHECK_EQ(lwip_server(0), DNS2);
    routes("0.0.0.0/1 wg", "128.0.0.0/1 wg");
    CHECK_EQ(lwip_server(0), 0);
    routes("default unreachable", NULL);
    CHECK_EQ(lwip_server(0), 0);
    route_out_use(&(route_table_t){.unread = true});
    dns_servers_use();
    CHECK_EQ(lwip_server(0), 0);
    CHECK_EQ(dns_servers_wifi(w), 1);
    routes(NULL, NULL);
    ip4_addr_t fixed[DNS_MAX_SERVERS] = {{lwip_htonl(0x01010101)}};
    dns_servers_fixed(fixed);
    CHECK_EQ(lwip_server(0), 0x01010101);
    lease(DNS1, DNS2);
    CHECK_EQ(lwip_server(0), 0x01010101);
    CHECK_EQ(lwip_server(1), 0);
    dns_servers_fixed(NULL);
    CHECK_EQ(lwip_server(0), DNS1);
    lease(0, 0);                            // a reply that names none
    CHECK_EQ(lwip_server(0), DNS1);
    dns_servers_off(true);                  // the board's own network runs
    CHECK_EQ(lwip_server(0) | lwip_server(1), 0);
    lease(DNS1, DNS2);
    CHECK_EQ(lwip_server(0) | lwip_server(1), 0);
    dns_servers_tunnel((ip4_addr_t[DNS_MAX_SERVERS]){{lwip_htonl(0xc0a80109)}});
    routes("default wg", NULL);
    CHECK_EQ(lwip_server(0) | lwip_server(1), 0);
    CHECK_EQ(route_out_find(0xc0a80109).interface, FW_WIFI);    // no longer the tunnel's
    ip_addr_t google;
    IP_ADDR4(&google, 8, 8, 8, 8);
    dns_setserver(0, &google);              // the driver's, with the station
    dns_servers_off(true);
    CHECK_EQ(lwip_server(0) | lwip_server(1), 0);
    dns_servers_off(false);
    CHECK_EQ(lwip_server(0), 0xc0a80109);
    dns_servers_tunnel(NULL);
    routes(NULL, NULL);
    CHECK_EQ(lwip_server(0), DNS1);
    CHECK_EQ(lwip_server(1), DNS2);
}

static void start(void) {
    ip4_addr_t a = {lwip_htonl(US)}, m = {lwip_htonl(0xffffff00)}, g = {lwip_htonl(DNS1)};
    ip4_addr_t wa = {lwip_htonl(0x0a630002)}, none = {0};
    lwip_init();
    fw_open();
    netif_add(&wifi, &a, &m, &g, NULL, wifi_init, ip4_input);
    netif_set_up(&wifi);
    netif_set_link_up(&wifi);
    netif_add(&wg, &wa, &m, &none, NULL, wg_init, ip4_input);
    netif_set_up(&wg);
    netif_set_link_up(&wg);
    netif_set_default(NULL);
}

TEST_MAIN(start(); RUN(over_wifi_whatever_the_routes); RUN(tries); RUN(one_after_the_other); RUN(asked_from_in_an_answer);
          RUN(no_place_from_in_an_answer);
          RUN(whose_servers);)
