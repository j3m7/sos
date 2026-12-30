// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_dhcp.h"

#include <string.h>

#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/prot/ethernet.h"
#include "lwip/sys.h"
#include "lwip/udp.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "net/fw_in.h"

#define PORT_SERVER 67u
#define PORT_CLIENT 68u
#define NEWS        16u
#define FULL_S      60u                     // between two lines about no address left
#define SAY_S       60u
#define SAY_MOST    20u                     // lines in that time: all clients back at once, and some

static struct udp_pcb *pcb;                 // NULL: closed
static struct netif *on;
// 2.3 KB, while the network is to run (ap_dhcp_alloc()).
static struct {
    dhcpd_t server;
    uint8_t known[DHCPD_LEASES][6];         // the clients on the last list
    ap_dhcp_news_t news[NEWS];
    uint8_t out[DHCPD_ANSWER];
} *t;
static unsigned known_n;
static struct pbuf *waiting;
static uint8_t waiting_mac[6];
static unsigned news_n;
static uint32_t full_s;                     // 0: not said
static uint32_t say_s;                      // when the lines were last counted from none
static unsigned said, missed;

// Seconds since the start, from 1: sys_now() itself wraps after 49 days, and is asked more often.
static uint32_t now_s(void) {
    static uint32_t s = 1, ms;
    uint32_t gone = (sys_now() - ms) / 1000u;
    ms += gone * 1000u;
    s += gone;
    return s;
}

static void say(dhcpd_what_t what, const dhcpd_lease_t *who) {
    uint32_t now = now_s();
    if (what == DHCPD_FULL) {
        if (full_s && now - full_s < FULL_S)
            return;
        full_s = now;
    }
    if (!missed && now - say_s >= SAY_S) {  // what was missed is told first (ap_dhcp_news())
        say_s = now;
        said = 0;
    }
    if (news_n == NEWS || said == SAY_MOST) {
        missed++;
        return;
    }
    said++;
    t->news[news_n++] = (ap_dhcp_news_t){.what = what, .lease = who ? *who : (dhcpd_lease_t){0}};
    loop_wake(WAKE_NET);
}

static void handle(const struct pbuf *p, const uint8_t mac[6]) {
    uint8_t *out = t->out;
    const dhcpd_lease_t *who;
    dhcpd_what_t what = dhcpd_message(&t->server, now_s(), p->payload, p->len, mac, out, &who);
    if (what == DHCPD_NEW || what == DHCPD_FULL || what == DHCPD_IN_USE)
        say(what, who);
    if (what != DHCPD_NEW && what != DHCPD_ANSWERED)
        return;
    struct pbuf *a = pbuf_alloc(PBUF_TRANSPORT, sizeof(t->out), PBUF_RAM);
    if (!a)
        return;                             // it asks again
    pbuf_take(a, out, sizeof(t->out));
    ip_addr_t to = *IP_ADDR_BROADCAST;      // a client without an address answers no ARP
    uint32_t has = dhcpd_to(&t->server, out);
    if (has)
        ip_addr_set_ip4_u32(&to, lwip_htonl(has));
    udp_sendto_if(pcb, a, &to, PORT_CLIENT, on);
    pbuf_free(a);
}

static void received(void *arg, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)arg, (void)u, (void)from, (void)port;
    if (!p)
        return;
    // Who sent it, from the frame: its header is still in front of the IP header (cyw43_lwip.c gives
    // lwIP the whole frame in one piece). A datagram in fragments is none of a DHCP client's.
    const uint8_t *ip = (const uint8_t *)ip4_current_header();
    if (p->next || ip_current_input_netif() != on || (IPH_OFFSET(ip4_current_header()) & PP_HTONS(IP_OFFMASK | IP_MF))) {
        pbuf_free(p);
        return;
    }
    uint8_t mac[6];
    memcpy(mac, ((const struct eth_hdr *)(const void *)(ip - SIZEOF_ETH_HDR))->src.addr, sizeof(mac));
    for (unsigned i = 0; i < known_n; i++) {
        if (!memcmp(t->known[i], mac, 6)) {
            handle(p, mac);
            pbuf_free(p);
            return;
        }
    }
    if (waiting) {
        pbuf_free(p);
        return;
    }
    waiting = p;
    memcpy(waiting_mac, mac, 6);
    loop_wake(WAKE_NET);
}

void ap_dhcp_close(void) {
    if (pcb)
        udp_remove(pcb);
    if (waiting)
        pbuf_free(waiting);
    pcb = NULL;
    waiting = NULL;
    on = NULL;
    known_n = news_n = 0;
    full_s = say_s = 0;
    said = missed = 0;
    if (t)
        memset(t, 0, sizeof(*t));
}

bool ap_dhcp_alloc(void) {
    if (!t)
        t = heap_zalloc(HEAP_NET, sizeof(*t));
    return t != NULL;
}

void ap_dhcp_free(void) {
    if (pcb)                                // still open: in use
        return;
    void *was = t;
    t = NULL;
    heap_release(HEAP_NET, was);
}

bool ap_dhcp_open(struct netif *n, unsigned clients, const char *own_name, const char *domain,
                  bool routes) {
    ap_dhcp_close();
    pcb = t ? udp_new() : NULL;
    if (!pcb)
        return false;
    if (udp_bind(pcb, IP_ANY_TYPE, PORT_SERVER) != ERR_OK) {
        ap_dhcp_close();
        return false;
    }
    on = n;
    udp_bind_netif(pcb, n);
    ip_set_option(pcb, SOF_BROADCAST);
    fw_in_serves(pcb);
    uint8_t prefix = 0;
    for (uint32_t mask = lwip_ntohl(netif_ip4_netmask(n)->addr); mask; mask <<= 1)
        prefix++;
    dhcpd_start(&t->server, lwip_ntohl(netif_ip4_addr(n)->addr), prefix, clients, own_name, domain);
    t->server.routes = routes;
    udp_recv(pcb, received, NULL);
    return true;
}

void ap_dhcp_rename(const char *own_name) {
    if (pcb)
        dhcpd_rename(&t->server, own_name);
}

bool ap_dhcp_waits(void) {
    return waiting != NULL;
}

void ap_dhcp_clients(const uint8_t (*macs)[6], unsigned n) {
    if (!pcb)
        return;
    known_n = n < DHCPD_LEASES ? n : DHCPD_LEASES;
    memcpy(t->known, macs, known_n * sizeof(t->known[0]));
    dhcpd_clients(&t->server, now_s(), macs, known_n);
    struct pbuf *p = waiting;
    waiting = NULL;
    for (unsigned i = 0; p && i < known_n; i++) {
        if (!memcmp(t->known[i], waiting_mac, 6)) {
            handle(p, waiting_mac);
            break;
        }
    }
    if (p)
        pbuf_free(p);
}

bool ap_dhcp_news(ap_dhcp_news_t *out) {
    if (!news_n) {
        if (!missed || now_s() - say_s < SAY_S)
            return false;
        *out = (ap_dhcp_news_t){.what = DHCPD_NOTHING, .missed = missed};
        missed = 0;
        return true;
    }
    *out = t->news[0];
    memmove(t->news, t->news + 1, --news_n * sizeof(t->news[0]));
    return true;
}

const dhcpd_t *ap_dhcp_table(uint32_t *now) {
    *now = now_s();
    return pcb ? &t->server : NULL;
}

bool ap_dhcp_lease(const uint8_t mac[6], dhcpd_lease_t *out) {
    const dhcpd_lease_t *l = pcb ? dhcpd_of(&t->server, now_s(), mac) : NULL;
    if (l)
        *out = *l;
    return l != NULL;
}
