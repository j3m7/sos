// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_dns.h"

#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/udp.h"

#include "net/ap_dhcp.h"
#include "net/dns_local.h"
#include "net/dns_relay.h"
#include "net/dnsd.h"
#include "net/fw_in.h"
#include "net/wifi.h"

#define PORT 53u

static struct udp_pcb *pcb;                 // NULL: closed
static struct netif *on;
#if SOS_HAVE_FORWARD
static bool relays;
#endif

// A client picks its own name. With a network joined, a bare one is that network's to answer, or a
// client could take the place of a host there (docs/design/ap-and-station.md §7).
static uint32_t own_lookup(const char *name, size_t n) {
    uint32_t now;
    const dhcpd_t *d = ap_dhcp_table(&now);
    return d ? dnsd_lookup(d, now, name, n, !wifi_joined()) : 0;
}

static void received(void *arg, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)arg;
    if (!p)
        return;
    uint32_t now;
    const dhcpd_t *d = ap_dhcp_table(&now);
    size_t n = 0;
    struct pbuf *a = NULL;
    // To the board itself, not to everybody; in one piece, as the driver gives every frame.
    if (d && !p->next && ip_current_input_netif() == on &&
        ip4_addr_eq(ip4_current_dest_addr(), netif_ip4_addr(on)))
        a = pbuf_alloc(PBUF_TRANSPORT, DNSD_ANSWER, PBUF_RAM);      // in one piece; none: it asks again
    if (a)
        n = dnsd_answer(d, now, p->payload, p->len, a->payload);
#if SOS_HAVE_FORWARD
    if (n && relays && dnsd_refused(a->payload) && dns_relay_ask(p, from, port, u, on))
        n = 0;
#endif
    ip_addr_t to = *from;
    pbuf_free(p);
    if (n) {
        pbuf_realloc(a, (u16_t)n);
        udp_sendto_if(u, a, &to, port, on);
    }
    if (a)
        pbuf_free(a);
}

void ap_dns_close(void) {
    dns_local_ask(NULL);
#if SOS_HAVE_FORWARD
    dns_relay_close();
    relays = false;
#endif
    if (pcb)
        udp_remove(pcb);
    pcb = NULL;
    on = NULL;
}

bool ap_dns_open(struct netif *n, bool asks) {
    ap_dns_close();
    dns_local_ask(own_lookup);              // these need no socket
    pcb = udp_new();
    if (!pcb)
        return false;
    if (udp_bind(pcb, IP_ANY_TYPE, PORT) != ERR_OK) {
        udp_remove(pcb);
        pcb = NULL;
        return false;
    }
    on = n;
#if SOS_HAVE_FORWARD
    relays = asks;
#else
    (void)asks;
#endif
    udp_bind_netif(pcb, n);
    fw_in_serves(pcb);
    udp_recv(pcb, received, NULL);
    return true;
}
