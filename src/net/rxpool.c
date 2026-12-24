// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "rxpool.h"

#include <stdbool.h>

#include "lwip/etharp.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/iana.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip.h"
#include "lwip/tcp.h"

_Static_assert(RXPOOL_CONN == TCP_OOSEQ_MAX_PBUFS, "config/lwipopts.h checks the pool by it");
_Static_assert(RXPOOL_IN_TOTAL < RXPOOL_TOTAL && RXPOOL_TOTAL + 4 <= PBUF_POOL_SIZE,
               "buffers stay free for the frames that come next");

static bool incoming(const struct tcp_pcb *pcb) {
    return pcb->listener != NULL && pcb->prio <= TCP_PRIO_NORMAL;
}

static unsigned held(const struct tcp_pcb *pcb) {
    unsigned n = pcb->refused_data ? pbuf_clen(pcb->refused_data) : 0;
    for (const struct tcp_seg *s = pcb->ooseq; s; s = s->next)
        n += pbuf_clen(s->p);
    return n;
}

static unsigned left(unsigned limit, unsigned used) {
    return used < limit ? limit - used : 0;
}

unsigned short sos_ooseq_limit(const struct tcp_pcb *pcb) {
    unsigned all = 0, in = 0;
    for (const struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (p == pcb)
            continue;
        unsigned n = held(p);
        all += n;
        if (incoming(p))
            in += n;
    }
    unsigned limit = incoming(pcb) ? RXPOOL_IN_CONN : RXPOOL_CONN;
    if (incoming(pcb) && left(RXPOOL_IN_TOTAL, in) < limit)
        limit = left(RXPOOL_IN_TOTAL, in);
    if (left(RXPOOL_TOTAL, all) < limit)
        limit = left(RXPOOL_TOTAL, all);
    return (unsigned short)limit;
}

// For our DHCP client? (Its server speaks before we have the network's address, or while we still
// have another network's.)
static int for_dhcp(const struct pbuf *p) {
    const u8_t *b = p->payload;
    unsigned hlen = IPH_HL_BYTES((const struct ip_hdr *)p->payload);
    return b[9] == IP_PROTO_UDP && hlen >= IP_HLEN && p->len >= hlen + 4 && b[hlen + 2] == 0 &&
           b[hlen + 3] == LWIP_IANA_PORT_DHCP_CLIENT;
}

int sos_ip4_input(struct pbuf *p, struct netif *inp) {
    if (!(inp->flags & NETIF_FLAG_ETHARP) || p->len < IP_HLEN)
        return 0;
    const struct ip_hdr *ip = p->payload;
    // lwIP takes a packet for any interface's address from any of them. The tunnel's
    // (net/wg_if.h) is only for what came through it, and nobody on this network has an address
    // of the tunnel's: the answer would go to the peer. (The two never share a subnet, but the DHCP
    // server of a network that will share it must be heard.)
    const struct netif *n;
    NETIF_FOREACH(n) {
        if (n != inp && IPH_V(ip) == 4 && !for_dhcp(p) && !ip4_addr_isany(netif_ip4_addr(n)) &&
            (ip->dest.addr == netif_ip4_addr(n)->addr ||
             ((ip->src.addr ^ netif_ip4_addr(n)->addr) & netif_ip4_netmask(n)->addr) == 0)) {
            pbuf_free(p);
            return 1;
        }
    }
    unsigned hlen = IPH_HL_BYTES(ip);
    if (IPH_V(ip) != 4 || hlen < IP_HLEN || p->len <= hlen || IPH_PROTO(ip) != IP_PROTO_ICMP ||
        ((const u8_t *)p->payload)[hlen] != ICMP_ECHO)
        return 0;
    ip4_addr_t src, dest;
    ip4_addr_copy(src, ip->src);
    ip4_addr_copy(dest, ip->dest);
    if (!ip4_addr_cmp(&dest, netif_ip4_addr(inp)))
        return 0;           // lwIP answers none of the others
    // Where lwIP would send the reply (etharp_output()): the sender, or the gateway to it. A
    // link-local sender is on the link whatever the netmask.
    const ip4_addr_t *next = &src;
    if (!ip4_addr_netcmp(&src, netif_ip4_addr(inp), netif_ip4_netmask(inp)) &&
        !ip4_addr_islinklocal(&src))
        next = netif_ip4_gw(inp);
    struct eth_addr *mac;
    const ip4_addr_t *found;
    if (ip4_addr_isany(next) || etharp_find_addr(inp, next, &mac, &found) >= 0)
        return 0;
    etharp_request(inp, next);
    pbuf_free(p);
    return 1;
}
