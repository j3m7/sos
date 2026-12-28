// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Frames that end inside a header, into the real lwIP from the SDK with the patches in
// src/net/patches: each is dropped without a read past its end. Every frame is in a block of
// exactly its size, so that AddressSanitizer stops on such a read.

#include <stdlib.h>
#include <string.h>

#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "netif/ethernet.h"
#include "fw_open.h"
#include "test.h"

u32_t sys_now(void) {
    return 5000;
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

#define ETH 14
#define ARP 28

static struct netif wifi;
static int sent;                            // frames the board sent

static err_t wifi_link(struct netif *n, struct pbuf *p) {
    (void)n;
    (void)p;
    sent++;
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = wifi_link;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->hwaddr[0] = 2;
    n->hwaddr[5] = 7;
    n->name[0] = 'w';
    n->name[1] = '0';
    n->flags = NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

// The first `len` bytes of the frame, received. With `skip`, that many are taken off the front
// first and the rest goes to ip4_input().
static void receive(const uint8_t *frame, size_t len, size_t skip) {
    uint8_t *b = malloc(len);
    CHECK(b != NULL);
    if (!b)
        return;
    memcpy(b, frame, len);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_REF);
    CHECK(p != NULL);
    if (p) {
        p->payload = b;
        if (skip) {
            CHECK_EQ(pbuf_remove_header(p, skip), 0);
            ip4_input(p, &wifi);
        } else {
            ethernet_input(p, &wifi);
        }
    }
    free(b);
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF]->used, 0);  // the packet was freed
}

// 10.0.0.2 asks for the address of 10.0.0.1, which is ours.
static const uint8_t arp[ETH + ARP] = {
    255, 255, 255, 255, 255, 255, 2, 0, 0, 0, 0, 9, 8, 6,
    0, 1, 8, 0, 6, 4, 0, 1, 2, 0, 0, 0, 0, 9, 10, 0, 0, 2, 0, 0, 0, 0, 0, 0, 10, 0, 0, 1};

TEST(short_arp_is_dropped) {
    for (size_t len = ETH + 1; len < ETH + ARP; len++) {
        STAT_COUNTER lenerr = lwip_stats.etharp.lenerr, drop = lwip_stats.etharp.drop;
        sent = 0;
        receive(arp, len, 0);
        CHECK_EQ(sent, 0);
        CHECK_EQ(lwip_stats.etharp.lenerr, lenerr + 1);
        CHECK_EQ(lwip_stats.etharp.drop, drop + 1);
    }
}

TEST(whole_arp_is_answered) {
    STAT_COUNTER lenerr = lwip_stats.etharp.lenerr;
    sent = 0;
    receive(arp, sizeof(arp), 0);
    CHECK_EQ(sent, 1);
    CHECK_EQ(lwip_stats.etharp.lenerr, lenerr);
}

// A UDP packet to the DHCP client's port, for another address: every length up to the whole of both
// headers, by way of Ethernet and straight into ip4_input() (from no byte at all). From 20 bytes on
// it is SOS's filter that drops them.
TEST(short_ip_and_udp_are_dropped) {
    for (size_t ip = 0; ip < 20 + 8; ip++) {
        uint8_t f[ETH + 20 + 8] = {2, 0, 0, 0, 0, 7, 2, 0, 0, 0, 0, 9, 8, 0,
                                   0x45, 0, 0, (uint8_t)ip, 0, 0, 0, 0, 64, 17, 0, 0,
                                   10, 0, 0, 2, 10, 0, 0, 77, 0, 67, 0, 68, 0, 8, 0, 0};
        u16_t c = inet_chksum(f + ETH, 20);
        memcpy(f + ETH + 10, &c, 2);
        sent = 0;
        receive(f, ETH + ip, ETH);
        if (ip)
            receive(f, ETH + ip, 0);
        CHECK_EQ(sent, 0);
    }
}

// The one packet for an address that isn't ours that the filter lets through: a DHCP server's answer.
// lwIP takes it only with the whole UDP header in the first buffer.
TEST(udp_header_in_two_buffers_is_dropped) {
    uint8_t ip[20 + 8] = {0x45, 0, 0, 28, 0, 0, 0, 0, 64, 17, 0, 0,
                          10, 0, 0, 2, 10, 0, 0, 77, 0, 67, 0, 68, 0, 8, 0, 0};
    u16_t c = inet_chksum(ip, 20);
    memcpy(ip + 10, &c, 2);
    CHECK_EQ(dhcp_start(&wifi), ERR_OK);    // the filter lets it in only while we ask
    for (size_t first = 20; first <= sizeof(ip); first++) {
        uint8_t *b = malloc(first);
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)first, PBUF_REF);
        CHECK(b && p);
        if (!b || !p)
            return;
        memcpy(b, ip, first);
        p->payload = b;
        if (first < sizeof(ip)) {
            struct pbuf *q = pbuf_alloc(PBUF_RAW, (u16_t)(sizeof(ip) - first), PBUF_REF);
            CHECK(q != NULL);
            if (!q)
                return;
            q->payload = ip + first;
            pbuf_cat(p, q);
        }
        STAT_COUNTER udp = lwip_stats.udp.recv;
        ip4_input(p, &wifi);
        CHECK_EQ(lwip_stats.udp.recv - udp, first == sizeof(ip));
        CHECK_EQ(lwip_stats.memp[MEMP_PBUF]->used, 0);
        free(b);
    }
    dhcp_stop(&wifi);
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    lwip_init();
    fw_open();
    ip4_addr_t us, mask, none = {0};
    IP4_ADDR(&us, 10, 0, 0, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    netif_add(&wifi, &us, &mask, &none, NULL, wifi_init, ethernet_input);
    netif_set_default(&wifi);
    netif_set_up(&wifi);
    RUN(short_arp_is_dropped);
    RUN(whole_arp_is_answered);
    RUN(short_ip_and_udp_are_dropped);
    RUN(udp_header_in_two_buffers_is_dropped);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
