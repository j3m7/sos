// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw_in.h"

#include <string.h>

#include "lwip/dhcp.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/dhcp.h"
#include "lwip/prot/iana.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/udp.h"
#include "net/fw_pass.h"
#include "net/route_out.h"

#define IP_LEN              20u
#define QUOTE               (IP_LEN + 8u)   // what an ICMP error quotes
#define UDP_SERVES          0x80u           // in a UDP socket's flags: lwIP uses the low four
#define CODE_PROHIBITED     13u             // "communication administratively prohibited"

static fw_set_t set;                        // closed until it is given the saved rules
static fw_limit_t limits[FW_INTERFACES];
static fw_in_stats_t stats[FW_INTERFACES];
static uint32_t refusals[FW_NO_RULE + FW_INTERFACES];
static fw_refused_t last;
static bool (*pings)(uint16_t id, uint32_t to);

#if SOS_HAVE_FORWARD
static fw_flows_t flows;
#endif

void fw_in_use(const fw_set_t *s) {
    set = *s;
    memset(refusals, 0, sizeof(refusals));
    last.before = true;
#if SOS_HAVE_FORWARD
    memset(&flows, 0, sizeof(flows));       // answers wait for the new rules' word too
#endif
}

void fw_in_serves(struct udp_pcb *u) {
    udp_set_flags(u, UDP_SERVES);
}

void fw_in_pings(bool (*ours)(uint16_t id, uint32_t to)) {
    pings = ours;
}

fw_in_stats_t fw_in_stats(unsigned interface) {
    return interface < FW_INTERFACES ? stats[interface] : (fw_in_stats_t){0};
}

uint32_t fw_in_refusals(unsigned rule) {
    return rule < FW_NO_RULE + FW_INTERFACES ? refusals[rule] : 0;
}

bool fw_in_any_refused(void) {
    return *(const volatile uint32_t *)&last.n != 0;
}

bool fw_in_refused(fw_refused_t *r) {
    *r = last;
    last.n = 0;
    return r->n != 0;
}

// The packet wasn't let through: was it a rule, or that none fits?
static void count_refusal(const fw_packet_t *p, fw_action_t a, int rule, bool for_us) {
    if (rule >= 0 ? set.rule[rule].verdict == FW_ALLOW : rule == FW_NOT_JUDGED || a != FW_SILENT)
        return;                             // let in, but the answer would be over the limit
    refusals[rule >= 0 ? (unsigned)rule : FW_NO_RULE + p->interface]++;
    if (!for_us || (p->protocol == FW_TCP && (p->tcp_flags & (FW_TCP_SYN | FW_TCP_ACK)) != FW_TCP_SYN))
        return;
    const bool ports = p->protocol == FW_TCP || p->protocol == FW_UDP;
    last = (fw_refused_t){.n = last.n + 1, .from = p->from, .from_port = ports ? p->from_port : 0,
                          .number = ports ? p->to_port : p->protocol == FW_ICMP ? p->icmp_type : 0,
                          .protocol = p->protocol, .interface = p->interface, .rule = (int8_t)rule};
}

// --- the addresses ------------------------------------------------------------------------------

// May a packet on inp come from there?
static bool source_ok(const ip4_addr_t *from, const struct netif *inp) {
    if (ip4_addr_isbroadcast(from, inp) || ip4_addr_ismulticast(from) ||    // 0.0.0.0 too
        ip4_addr_isloopback(from) || ip4_addr_eq(from, netif_ip4_addr(inp)))
        return false;
    return true;
}

// Has it a DHCP client that is running? One that was stopped for a fixed address stays there.
static bool asks_dhcp(const struct netif *n) {
    const struct dhcp *d = netif_dhcp_data(n);
    return d && d->state != DHCP_STATE_OFF;
}

// A client of the board's own network that has no address yet asks the DHCP server for one. Only the
// check on its source is skipped, and only while the server runs: the rules decide.
static bool asks_for_address(const fw_packet_t *p, fw_socket_t socket) {
    return p->interface == FW_AP && !p->from && p->to == UINT32_MAX && p->protocol == FW_UDP &&
           p->from_port == FW_DHCP_CLIENT_PORT && p->to_port == FW_DHCP_PORT && socket == FW_LISTENS;
}

// --- what answers the board (docs/design/firewall.md §2) ----------------------------------------

static bool on_netif(uint8_t bound_to, const struct netif *inp) {
    return bound_to == NETIF_NO_INDEX || bound_to == netif_get_index(inp);
}

static bool is(const ip_addr_t *a, uint32_t ip) {
    return ip_2_ip4(a)->addr == lwip_htonl(ip);
}

static bool any_or(const ip_addr_t *a, uint32_t ip) {
    return ip_addr_isany(a) || is(a, ip);
}

static bool has_connection(const struct tcp_pcb *list, const fw_packet_t *p,
                           const struct netif *inp) {
    for (const struct tcp_pcb *c = list; c; c = c->next)
        if (c->remote_port == p->from_port && c->local_port == p->to_port &&
            is(&c->remote_ip, p->from) && is(&c->local_ip, p->to) && on_netif(c->netif_idx, inp))
            return true;
    return false;
}

static fw_socket_t tcp_socket(const fw_packet_t *p, const struct netif *inp) {
    if ((p->tcp_flags & (FW_TCP_SYN | FW_TCP_ACK)) != FW_TCP_SYN &&
        (has_connection(tcp_active_pcbs, p, inp) || has_connection(tcp_tw_pcbs, p, inp)))
        return FW_ANSWERS;
    for (const struct tcp_pcb_listen *l = tcp_listen_pcbs.listen_pcbs; l; l = l->next)
        if (l->local_port == p->to_port && any_or(&l->local_ip, p->to) &&
            on_netif(l->netif_idx, inp))
            return FW_LISTENS;
    return FW_NO_SOCKET;
}

static fw_socket_t udp_socket(const fw_packet_t *p, const struct netif *inp, bool for_us) {
    bool waits = false, serves = false;     // unconnected ones: lwIP picks by their order
    for (const struct udp_pcb *u = udp_pcbs; u; u = u->next) {
        if (u->local_port != p->to_port || (for_us && !any_or(&u->local_ip, p->to)) ||
            !on_netif(u->netif_idx, inp))
            continue;
        if (u->flags & UDP_SERVES)
            serves = true;
        else if (!(u->flags & UDP_FLAGS_CONNECTED))
            waits = true;
        else if (u->remote_port == p->from_port && any_or(&u->remote_ip, p->from))
            return FW_ANSWERS;
    }
    return serves ? FW_LISTENS : waits ? FW_ANSWERS : FW_NO_SOCKET;
}

// Does it answer a socket that is tied to this interface, and to the one host it comes from? Such a
// socket doesn't follow the routes (routing.md §5), so what they say about the sender doesn't count.
static bool answers_tied(const fw_packet_t *p, const struct netif *inp) {
    const uint8_t here = netif_get_index(inp);
    if (p->protocol == FW_UDP) {
        for (const struct udp_pcb *u = udp_pcbs; u; u = u->next)
            if (u->netif_idx == here && u->local_port == p->to_port &&
                (u->flags & UDP_FLAGS_CONNECTED) && u->remote_port == p->from_port &&
                is(&u->remote_ip, p->from))
                return true;
    } else if (p->protocol == FW_TCP) {
        for (int turn = 0; turn < 2; turn++)
            for (const struct tcp_pcb *c = turn ? tcp_tw_pcbs : tcp_active_pcbs; c; c = c->next)
                if (c->netif_idx == here && c->remote_port == p->from_port &&
                    c->local_port == p->to_port && is(&c->remote_ip, p->from))
                    return true;
    }
    return false;
}

static fw_socket_t find_socket(const fw_packet_t *p, const struct netif *inp, bool for_us) {
    switch (p->protocol) {
    case FW_TCP:
        return tcp_socket(p, inp);
    case FW_UDP:
        return udp_socket(p, inp, for_us);
    case FW_ICMP:
        if (!for_us || !pings)
            return FW_NO_SOCKET;
        if (p->icmp_type == FW_ECHO_REPLY)
            return pings(p->icmp_id, 0) ? FW_ANSWERS : FW_NO_SOCKET;
        return p->quotes_echo && p->quoted_from == p->to && pings(p->quoted_id, p->quoted_to)
                   ? FW_ANSWERS : FW_NO_SOCKET;
    default:
        return FW_NO_SOCKET;
    }
}

// --- refusals -----------------------------------------------------------------------------------

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// The reset lwIP answers with where there is no connection (tcp_input()). fw_read() has seen that
// all of TCP's header is there.
static void send_reset(const fw_packet_t *p, const uint8_t *head, struct netif *inp) {
    const uint8_t *t = head + IP_LEN;
    uint32_t len = p->len - IP_LEN - (t[12] >> 4) * 4u + !!(p->tcp_flags & FW_TCP_SYN) +
                   !!(p->tcp_flags & FW_TCP_FIN);
    ip_addr_t us, them;
    ip_addr_set_ip4_u32(&us, lwip_htonl(p->to));
    ip_addr_set_ip4_u32(&them, lwip_htonl(p->from));
    tcp_rst_netif(inp, get32(t + 8), get32(t + 4) + len, &us, &them, p->to_port, p->from_port);
}

// "Unreachable", out of the interface the packet came in on. lwIP's own (icmp_dest_unreach()) takes
// the route to the sender instead.
static void send_unreachable(const fw_packet_t *p, const uint8_t *head, uint8_t code,
                             struct netif *inp) {
    uint16_t quote = p->len < QUOTE ? p->len : QUOTE;
    struct pbuf *q = pbuf_alloc(PBUF_IP, (uint16_t)(8 + quote), PBUF_RAM);
    if (!q)
        return;
    uint8_t *b = q->payload;                // PBUF_RAM: one piece
    memset(b, 0, 8);
    b[0] = FW_UNREACHABLE;
    b[1] = code;
    memcpy(b + 8, head, quote);
    uint16_t sum = inet_chksum(b, q->len);
    memcpy(b + 2, &sum, 2);
    ip4_addr_t to = {lwip_htonl(p->from)};
    MIB2_STATS_INC(mib2.icmpoutmsgs);
    ip4_output_if(q, netif_ip4_addr(inp), &to, ICMP_TTL, 0, IP_PROTO_ICMP, inp);
    pbuf_free(q);
}

// --- connections there are -----------------------------------------------------------------------

unsigned fw_in_interface(uint32_t address) {
    const struct netif *n;
    NETIF_FOREACH(n) {
        if (address && netif_ip4_addr(n)->addr == lwip_htonl(address))
            return route_out_number(n);
    }
    return FW_INTERFACES;
}

static bool refused_now(const struct tcp_pcb *c) {
    if (c->local_port != set.ssh_port && c->local_port != set.http_port)
        return false;
    const fw_packet_t syn = {
        .interface = (uint8_t)fw_in_interface(lwip_ntohl(ip_2_ip4(&c->local_ip)->addr)),
        .protocol = FW_TCP, .from = lwip_ntohl(ip_2_ip4(&c->remote_ip)->addr),
        .from_port = c->remote_port, .to_port = c->local_port, .tcp_flags = FW_TCP_SYN};
    int rule;
    return fw_judge(&set, &syn, &rule) != FW_ALLOW;
}

unsigned fw_in_close(void) {
    unsigned n = 0;
    struct tcp_pcb *c = tcp_active_pcbs;
    while (c) {
        if (refused_now(c)) {
            tcp_abort(c);                   // its callback may have ended others: from the start
            c = tcp_active_pcbs;
            n++;
        } else {
            c = c->next;
        }
    }
    return n;
}

// --- for other hosts ----------------------------------------------------------------------------

#if SOS_HAVE_FORWARD
static bool forward;
static const struct pbuf *passing;          // compared, never followed
static uint32_t passed[FW_INTERFACES];

void fw_in_forward(bool on) {
    forward = on;
    memset(&flows, 0, sizeof(flows));
    passing = NULL;
    route_out_pass(0, 0);
}

bool fw_in_passes(const struct pbuf *p) {
    return p && p == passing;
}

uint32_t fw_in_passed(unsigned interface) {
    return interface < FW_INTERFACES ? passed[interface] : 0;
}

// lwIP takes a packet for any address of the board's from any interface, and one for any of its networks'
// broadcast addresses: those are never passed on, nor handed to it.
static bool for_the_board(const ip4_addr_t *to) {
    const struct netif *n;
    NETIF_FOREACH(n) {
        if (ip4_addr_eq(to, netif_ip4_addr(n)) || ip4_addr_isbroadcast(to, n))
            return true;
    }
    return false;
}

// Is it from a host of one of the two networks to one behind the other?
static bool between(const fw_packet_t *p, const struct pbuf *b, const ip4_addr_t *from, const ip4_addr_t *to,
                    const struct netif *inp) {
    if (!forward || (p->interface != FW_AP && p->interface != FW_WIFI) ||
        (b->flags & (PBUF_FLAG_LLBCAST | PBUF_FLAG_LLMCAST)) || !source_ok(from, inp) ||
        !route_out_source_ok(p->interface, p->from) || for_the_board(to))
        return false;
    // This network, loopback, multicast and what is above; and link-local, which stays on its link.
    unsigned first = p->to >> 24;
    if (!first || first == 127 || first >= 224 || p->to >> 16 == 0xa9fe || p->from >> 16 == 0xa9fe)
        return false;
    // DHCP is each network's own. lwIP would take what is for a client's port for the board's client.
    if (p->protocol == FW_UDP && (p->to_port == FW_DHCP_PORT || p->to_port == FW_DHCP_CLIENT_PORT))
        return false;
    // Both ways: an answer, or an error of lwIP's about it, goes to where the source leads. With the tunnel as the
    // default route that isn't here for a source from the internet.
    route_found_t way = route_out_find(p->to), back = route_out_find(p->from);
    return back.state == ROUTE_OK && back.interface == p->interface && way.state == ROUTE_OK && way.interface == (p->interface == FW_AP ? FW_WIFI : FW_AP);
}
#endif

// --- all of it ----------------------------------------------------------------------------------

static bool drop(struct pbuf *p) {
    MIB2_STATS_INC(mib2.ipindiscards);
    pbuf_free(p);
    return false;
}

bool fw_in(struct pbuf *p, struct netif *inp) {
    unsigned i = route_out_number(inp);
    if (i >= FW_INTERFACES)
        return drop(p);
#if SOS_HAVE_FORWARD
    passing = NULL;
    route_out_pass(0, 0);
#endif
    uint8_t head[FW_HEAD];
    fw_packet_t pkt;
    size_t have = pbuf_copy_partial(p, head, sizeof(head), 0);
    if (!fw_read(&pkt, (uint8_t)i, head, have, p->tot_len)) {
        stats[i].dropped++;
        return drop(p);
    }
    // The DHCP server speaks before we have the network's address, or while we still have another
    // network's.
    if (pkt.protocol == FW_UDP && pkt.to_port == LWIP_IANA_PORT_DHCP_CLIENT &&
        pkt.from_port == LWIP_IANA_PORT_DHCP_SERVER && asks_dhcp(inp))
        return true;
    // lwIP takes a packet for any interface's address from any of them. Here each has only its own:
    // nobody on Wi-Fi is to reach the tunnel's, and the other way round.
    ip4_addr_t from = {lwip_htonl(pkt.from)}, to = {lwip_htonl(pkt.to)};
    bool for_us = !ip4_addr_isany_val(to) && ip4_addr_eq(&to, netif_ip4_addr(inp));
    // Nor from another interface's network, or one a route sends elsewhere: the answer would go there.
    // On the board's own network only from that network: no routers are behind its clients.
    fw_socket_t socket = find_socket(&pkt, inp, for_us);
    bool from_ok = asks_for_address(&pkt, socket) ||
                   (source_ok(&from, inp) && (route_out_source_ok(i, pkt.from) ||
                                              (i != FW_AP && answers_tied(&pkt, inp))));
    int rule = FW_NOT_JUDGED;
    fw_action_t a = FW_SILENT;
    if (for_us || ip4_addr_isbroadcast(&to, inp) || ip4_addr_ismulticast(&to)) {
        if (from_ok)
            a = fw_decide(&set, &limits[i], &pkt, socket, for_us, sys_now(), &rule);
    }
#if SOS_HAVE_FORWARD
    else if (between(&pkt, p, &from, &to, inp)) {
        pkt.passes = true;
        a = fw_pass(&set, &flows, &limits[i], &pkt, sys_now(), &rule);
        if (a == FW_TAKE) {
            passing = p;
            route_out_pass(pkt.from, pkt.to);
            passed[i]++;
        }
    }
#endif
    if (a == FW_TAKE)
        return true;
    count_refusal(&pkt, a, rule, for_us);
    switch (a) {
    case FW_TAKE:
        break;
    case FW_SILENT:
        stats[i].dropped++;
        return drop(p);
    case FW_LIMITED:
        stats[i].limited++;
        return drop(p);
    case FW_RESET:
        send_reset(&pkt, head, inp);
        break;
    case FW_NO_PORT:
        send_unreachable(&pkt, head, ICMP_DUR_PORT, inp);
        break;
    case FW_NO_PROTOCOL:
        send_unreachable(&pkt, head, ICMP_DUR_PROTO, inp);
        break;
    case FW_PROHIBITED:
        send_unreachable(&pkt, head, CODE_PROHIBITED, inp);
        break;
    }
    stats[i].refused++;
    return drop(p);
}
