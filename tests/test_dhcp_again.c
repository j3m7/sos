// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dhcp_again.c over the real lwIP from the SDK, built with config/lwipopts.h: what
// goes out when the request for an address is sent again, what lwIP's DHCP client keeps, and
// that its own repeats come when they would have.

#include <stdbool.h>
#include <string.h>

#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/prot/dhcp.h"
#include "lwip/sys.h"
#include "lwip/dns.h"
#include "net/dhcp_again.h"
#include "net/dns_servers.h"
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

#define SERVER  0xc0a80101u                 // 192.168.1.1
#define OFFERED 0xc0a80132u                 // 192.168.1.50
#define DHCP_AT (14 + 20 + 8)               // in a frame sent: after the Ethernet, IP and UDP headers
#define OPTIONS 240                         // in a DHCP message: after the fixed part and the cookie

static struct netif wifi;

// What the client sent: how many DHCP messages, and of the last one its type, exchange id and
// the address it asks for (0: none).
static struct {
    int n;
    uint8_t type;
    uint32_t xid, wants;
} out;

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static err_t wifi_link(struct netif *n, struct pbuf *p) {
    static uint8_t b[700];
    (void)n;
    size_t len = pbuf_copy_partial(p, b, sizeof(b), 0);
    if (len < DHCP_AT + OPTIONS || b[12] != 8 || b[13] != 0 || b[23] != 17 || b[37] != 67)
        return ERR_OK;                      // not a message for a DHCP server
    const uint8_t *m = b + DHCP_AT;
    out.n++;
    out.xid = get32(m + 4);
    out.type = 0;
    out.wants = 0;
    for (size_t i = DHCP_AT + OPTIONS; i + 1 < len && b[i] != 255; i += 2u + b[i + 1]) {
        if (b[i] == 53)
            out.type = b[i + 2];
        else if (b[i] == 50)
            out.wants = get32(b + i + 2);
    }
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = wifi_link;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->hwaddr[0] = 2;
    n->hwaddr[5] = 7;
    n->flags = NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

// The server's answer of that type to the exchange `xid`, for all.
static uint32_t dns[2];                     // the DNS servers it names, 0: none
static void answer(uint8_t type, uint32_t xid) {
    static uint8_t b[20 + 8 + OPTIONS + 32];
    memset(b, 0, sizeof(b));
    b[0] = 0x45;
    b[2] = (uint8_t)(sizeof(b) >> 8);
    b[3] = (uint8_t)sizeof(b);
    b[8] = 64;
    b[9] = 17;
    put32(b + 12, SERVER);
    put32(b + 16, 0xffffffffu);
    u16_t c = inet_chksum(b, 20);
    memcpy(b + 10, &c, 2);
    b[21] = 67;
    b[23] = 68;
    b[24] = (uint8_t)((sizeof(b) - 20) >> 8);
    b[25] = (uint8_t)(sizeof(b) - 20);      // no UDP checksum
    uint8_t *m = b + 28;
    m[0] = 2;                               // a reply
    m[1] = 1;
    m[2] = 6;
    put32(m + 4, xid);
    put32(m + 16, OFFERED);
    memcpy(m + 28, wifi.hwaddr, 6);
    put32(m + 236, 0x63825363u);
    uint8_t *o = m + OPTIONS;
    static const uint8_t options[] = {53, 1, 0, 54, 4, 192, 168, 1, 1, 51, 4, 0, 1, 81, 128,
                                      1, 4, 255, 255, 255, 0};
    memcpy(o, options, sizeof(options));
    o[2] = type;
    o += sizeof(options);
    if (dns[0]) {
        *o++ = 6;
        *o++ = dns[1] ? 8 : 4;
        for (unsigned i = 0; i < 2 && dns[i]; i++, o += 4)
            put32(o, dns[i]);
    }
    *o = 255;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)sizeof(b), PBUF_RAM);
    pbuf_take(p, b, (u16_t)sizeof(b));
    if (wifi.input(p, &wifi) != ERR_OK)
        pbuf_free(p);
}

static const struct dhcp *client(void) {
    return netif_dhcp_data(&wifi);
}

// A client that has just sent its first discover on a link that came up, as after a join.
static void joined(void) {
    netif_set_link_down(&wifi);
    dhcp_release_and_stop(&wifi);
    CHECK_EQ(dhcp_start(&wifi), ERR_OK);
    memset(&out, 0, sizeof(out));
    netif_set_link_up(&wifi);
}

// lwIP's DHCP tick, 500 ms each.
static void ticks(unsigned n) {
    for (unsigned i = 0; i < n; i++)
        dhcp_fine_tmr();
}

// The discover again: the same exchange, and lwIP's count and timer as they were.
TEST(a_discover_is_repeated_as_lwip_would) {
    joined();
    CHECK_EQ(out.n, 1);
    CHECK_EQ(out.type, DHCP_DISCOVER);
    CHECK_EQ(client()->state, DHCP_STATE_SELECTING);
    uint32_t xid = out.xid;
    u8_t tries = client()->tries;
    u16_t timeout = client()->request_timeout;
    CHECK_EQ(tries, 1);
    CHECK_EQ(timeout, 4);                   // lwIP's first repeat: 2 s
    CHECK(dhcp_again_wanted(&wifi));
    for (int i = 0; i < 6; i++) {
        dhcp_again(&wifi);
        CHECK_EQ(out.n, 2 + i);
        CHECK_EQ(out.type, DHCP_DISCOVER);
        CHECK_EQ(out.xid, xid);
        CHECK_EQ(out.wants, 0);
        CHECK_EQ(client()->state, DHCP_STATE_SELECTING);
        CHECK_EQ(client()->tries, tries);
        CHECK_EQ(client()->request_timeout, timeout);
    }
}

// lwIP's own repeats come at the ticks they would without the extra ones: 2 s after its first
// request, then 4 s later, the extra ones wherever they fall between.
TEST(lwips_own_repeats_keep_their_times) {
    joined();
    uint32_t xid = out.xid;
    ticks(1);
    dhcp_again(&wifi);
    ticks(2);
    dhcp_again(&wifi);
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 4);
    ticks(1);                               // the fourth tick: lwIP's first repeat
    CHECK_EQ(out.n, 5);
    CHECK_EQ(out.xid, xid);
    CHECK_EQ(client()->tries, 2);
    CHECK_EQ(client()->request_timeout, 8); // its second: 4 s
    ticks(3);
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 6);
    CHECK_EQ(client()->request_timeout, 5);
    ticks(4);
    CHECK_EQ(out.n, 6);
    ticks(1);
    CHECK_EQ(out.n, 7);
    CHECK_EQ(client()->tries, 3);
    CHECK_EQ(client()->request_timeout, 16);
}

// An offer that answers the first discover is taken after the discover was sent again.
TEST(an_answer_to_any_of_them_counts) {
    joined();
    uint32_t xid = out.xid;
    dhcp_again(&wifi);
    dhcp_again(&wifi);
    answer(DHCP_OFFER, xid);
    CHECK_EQ(client()->state, DHCP_STATE_REQUESTING);
    CHECK_EQ(out.type, DHCP_REQUEST);
    CHECK_EQ(out.wants, OFFERED);
}

// With an offer taken it is the request for that offer which goes out again: the offer is
// kept, and the server's yes then gives the address, after which nothing is sent.
TEST(an_offer_taken_is_kept) {
    joined();
    answer(DHCP_OFFER, out.xid);
    CHECK_EQ(client()->state, DHCP_STATE_REQUESTING);
    CHECK_EQ(out.n, 2);
    uint32_t xid = out.xid;
    u8_t tries = client()->tries;
    u16_t timeout = client()->request_timeout;
    CHECK(dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 3);
    CHECK_EQ(out.type, DHCP_REQUEST);
    CHECK_EQ(out.xid, xid);
    CHECK_EQ(out.wants, OFFERED);
    CHECK_EQ(client()->state, DHCP_STATE_REQUESTING);
    CHECK_EQ(client()->tries, tries);
    CHECK_EQ(client()->request_timeout, timeout);
    CHECK_EQ(lwip_ntohl(ip4_addr_get_u32(&client()->offered_ip_addr)), OFFERED);
    answer(DHCP_ACK, xid);
    CHECK_EQ(client()->state, DHCP_STATE_BOUND);
    CHECK_EQ(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&wifi))), OFFERED);
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 3);
}

static uint32_t resolver(u8_t i) {
    return lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(dns_getserver(i))));
}

// The lease's DNS servers, first and at a renewal, with the default route Wi-Fi's and another's
// (the patch lwip-dhcp-dns.patch).
TEST(the_leases_dns_servers) {
    static const uint32_t a = 0xc0a80135u, b = 0x08080404u, c = 0x01020304u;
    ip4_addr_t s[DNS_MAX_SERVERS];
    joined();
    dns[0] = a;
    dns[1] = b;
    answer(DHCP_OFFER, out.xid);
    answer(DHCP_ACK, out.xid);
    CHECK_EQ(client()->state, DHCP_STATE_BOUND);
    CHECK_EQ(resolver(0), a);
    CHECK_EQ(resolver(1), b);
    CHECK_EQ(dns_servers_wifi(s), 2);
    CHECK_EQ(lwip_ntohl(s[0].addr), a);
    CHECK_EQ(lwip_ntohl(s[1].addr), b);
    dns[0] = c;
    dns[1] = 0;
    CHECK_EQ(dhcp_renew(&wifi), ERR_OK);
    answer(DHCP_ACK, out.xid);
    CHECK_EQ(client()->state, DHCP_STATE_BOUND);
    CHECK_EQ(resolver(0), c);
    CHECK_EQ(resolver(1), 0);
    route_table_t t = {0};
    route_t r;
    CHECK(!route_parse(&r, "default wg") && route_put(&t, &r));
    route_out_use(&t);
    dns_servers_use();
    CHECK_EQ(resolver(0), 0);
    dns[0] = a;
    CHECK_EQ(dhcp_renew(&wifi), ERR_OK);
    answer(DHCP_ACK, out.xid);
    CHECK_EQ(resolver(0), 0);               // the renewal didn't put the LAN's back
    CHECK_EQ(dns_servers_wifi(s), 1);
    CHECK_EQ(lwip_ntohl(s[0].addr), a);
    route_out_use(&(route_table_t){0});
    dns_servers_use();
    CHECK_EQ(resolver(0), a);
    dns[0] = 0;
}

// When lwIP has asked for the offer for the last time its repeat is to start over; that is left
// as lwIP does it, with the count and the timer of the new start.
TEST(lwips_start_over_is_left_alone) {
    joined();
    answer(DHCP_OFFER, out.xid);
    CHECK_EQ(client()->state, DHCP_STATE_REQUESTING);
    netif_dhcp_data(&wifi)->tries = 6;
    netif_dhcp_data(&wifi)->request_timeout = 100;
    dhcp_again(&wifi);
    CHECK_EQ(client()->state, DHCP_STATE_SELECTING);
    CHECK_EQ(out.type, DHCP_DISCOVER);
    CHECK_EQ(client()->tries, 1);
    CHECK_EQ(client()->request_timeout, 4);
}

// Nothing goes out for an interface that isn't waiting for an address from DHCP.
TEST(nothing_when_not_waiting) {
    joined();
    netif_set_link_down(&wifi);                     // the link gone
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 1);

    netif_set_link_down(&wifi);                     // before the link is up: nothing asked yet
    dhcp_release_and_stop(&wifi);
    dhcp_start(&wifi);
    memset(&out, 0, sizeof(out));
    CHECK_EQ(client()->state, DHCP_STATE_INIT);
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 0);

    joined();                                       // an address kept on the same network
    answer(DHCP_OFFER, out.xid);
    answer(DHCP_ACK, out.xid);
    CHECK_EQ(client()->state, DHCP_STATE_BOUND);
    netif_set_link_down(&wifi);
    netif_set_link_up(&wifi);
    CHECK_EQ(client()->state, DHCP_STATE_REBOOTING);
    int n = out.n;
    u16_t timeout = client()->request_timeout;
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, n);
    CHECK_EQ(client()->request_timeout, timeout);
    // The server never says yes to keeping it: lwIP asks anew (a discover), the old address
    // still on the interface. Connections on it may live, and nothing is hurried.
    ticks(4 * 2 + 8 * 2 + 1);
    CHECK_EQ(client()->state, DHCP_STATE_SELECTING);
    CHECK_EQ(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&wifi))), OFFERED);
    n = out.n;
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, n);
    ip4_addr_t unset = {0};
    netif_set_addr(&wifi, &unset, &unset, &unset);  // without the address it would be
    CHECK(dhcp_again_wanted(&wifi));

    joined();                                       // the interface taken down
    netif_set_down(&wifi);
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 1);
    netif_set_up(&wifi);
    CHECK(dhcp_again_wanted(&wifi));

    joined();                                       // a lease being renewed
    answer(DHCP_OFFER, out.xid);
    answer(DHCP_ACK, out.xid);
    CHECK_EQ(dhcp_renew(&wifi), ERR_OK);
    CHECK_EQ(client()->state, DHCP_STATE_RENEWING);
    n = out.n;
    timeout = client()->request_timeout;
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, n);
    CHECK_EQ(client()->request_timeout, timeout);

    joined();                                       // DHCP stopped for a fixed address
    dhcp_stop(&wifi);
    CHECK_EQ(client()->state, DHCP_STATE_OFF);
    CHECK(!dhcp_again_wanted(&wifi));
    dhcp_again(&wifi);
    CHECK_EQ(out.n, 1);

    struct netif none = {0};                        // no DHCP client at all
    CHECK(!dhcp_again_wanted(&none));
    dhcp_again(&none);
}

// Only a client that has asked and waits for the answer: in no other state of lwIP's client,
// were it ever in one with the link up and without an address, is anything sent or changed.
TEST(only_while_asking) {
    for (u8_t s = DHCP_STATE_OFF; s <= DHCP_STATE_BACKING_OFF; s++) {
        joined();
        struct dhcp *d = netif_dhcp_data(&wifi);
        d->state = s;
        bool asking = s == DHCP_STATE_SELECTING || s == DHCP_STATE_REQUESTING;
        CHECK_EQ(dhcp_again_wanted(&wifi), asking);
        dhcp_again(&wifi);
        CHECK_EQ(out.n, asking ? 2 : 1);
        CHECK_EQ(d->state, s);
        CHECK_EQ(d->tries, 1);
        CHECK_EQ(d->request_timeout, 4);
        d->state = DHCP_STATE_SELECTING;
    }
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    lwip_init();
    fw_open();
    netif_add(&wifi, NULL, NULL, NULL, NULL, wifi_init, ip4_input);
    netif_set_default(&wifi);
    netif_set_up(&wifi);
    RUN(a_discover_is_repeated_as_lwip_would);
    RUN(lwips_own_repeats_keep_their_times);
    RUN(an_answer_to_any_of_them_counts);
    RUN(an_offer_taken_is_kept);
    RUN(the_leases_dns_servers); RUN(lwips_start_over_is_left_alone);
    RUN(nothing_when_not_waiting);
    RUN(only_while_asking);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
