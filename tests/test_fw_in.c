// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The filter for incoming traffic (src/net/fw_in.h) in front of the real lwIP from the SDK, built
// with config/lwipopts.h: what gets through, what is answered and by whom, on a Wi-Fi interface,
// on a tunnel and on the board's own Wi-Fi network. src/net/fw.c has its own test (test_fw.c).

#include <stdbool.h>
#include <string.h>

#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/raw.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "net/fw_in.h"
#include "net/route_out.h"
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

#define US      0x0a000001u                 // 10.0.0.1 on Wi-Fi
#define THEM    0x0a000002u
#define FAR     0x08080808u
#define WG_US   0x0a630001u                 // 10.99.0.1 in the tunnel
#define WG_THEM 0x0a630002u

#define AP_US   0xc0a80401u                 // 192.168.4.1 on the board's own network
#define AP_THEM 0xc0a80402u

static struct netif wifi, wg, ap;

// What the board sent last, and how many packets, by interface.
typedef struct {
    int n;
    size_t len;
    uint8_t ip[1500];
} sent_t;
static sent_t out_wifi, out_wg, out_ap;

static sent_t *sent_on(const struct netif *n) {
    return n == &wg ? &out_wg : n == &ap ? &out_ap : &out_wifi;
}

static err_t output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    (void)to;
    sent_t *s = sent_on(n);
    s->n++;
    s->len = pbuf_copy_partial(p, s->ip, sizeof(s->ip), 0);
    return ERR_OK;
}

static err_t linkoutput(struct netif *n, struct pbuf *p) {
    (void)n;
    (void)p;                                // ARP: none of these tests'
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = output;
    n->linkoutput = linkoutput;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->hwaddr[0] = 2;
    n->name[0] = 'w';                       // as the driver names its two
    n->name[1] = n == &ap ? '1' : '0';
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP | NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

static err_t wg_init(struct netif *n) {
    n->output = output;
    n->mtu = 1420;
    n->name[0] = 'w';
    n->name[1] = 'g';
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

// --- packets ------------------------------------------------------------------------------------

static uint8_t pkt[600];
static size_t pkt_len;

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v & 0xffff);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void sum_ip(void) {
    pkt[10] = pkt[11] = 0;
    u16_t c = inet_chksum(pkt, (u16_t)((pkt[0] & 15) * 4));
    memcpy(pkt + 10, &c, 2);
}

static void ip(uint8_t protocol, uint32_t from, uint32_t to, size_t data) {
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x45;
    pkt_len = 20 + data;
    put16(pkt + 2, (unsigned)pkt_len);
    pkt[8] = 64;
    pkt[9] = protocol;
    put32(pkt + 12, from);
    put32(pkt + 16, to);
    sum_ip();
}

static void sum_l4(size_t at) {
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(pkt_len - 20), PBUF_RAM);
    pbuf_take(p, pkt + 20, (u16_t)(pkt_len - 20));
    ip4_addr_t from, to;
    memcpy(&from, pkt + 12, 4);
    memcpy(&to, pkt + 16, 4);
    u16_t c = inet_chksum_pseudo(p, pkt[9], (u16_t)(pkt_len - 20), &from, &to);
    memcpy(pkt + 20 + at, &c, 2);
    pbuf_free(p);
}

static void tcp(uint32_t from, uint32_t to, unsigned from_port, unsigned to_port, uint8_t flags,
                uint32_t seq, uint32_t ack, size_t data) {
    ip(IP_PROTO_TCP, from, to, 20 + data);
    put16(pkt + 20, from_port);
    put16(pkt + 22, to_port);
    put32(pkt + 24, seq);
    put32(pkt + 28, ack);
    pkt[32] = 0x50;
    pkt[33] = flags;
    put16(pkt + 34, 8000);
    sum_l4(16);
}

static void udp(uint32_t from, uint32_t to, unsigned from_port, unsigned to_port) {
    ip(IP_PROTO_UDP, from, to, 12);
    put16(pkt + 20, from_port);
    put16(pkt + 22, to_port);
    put16(pkt + 24, 12);
    sum_l4(6);
}

static void sum_icmp(void) {
    pkt[22] = pkt[23] = 0;
    u16_t c = inet_chksum(pkt + 20, (u16_t)(pkt_len - 20));
    memcpy(pkt + 22, &c, 2);
}

static void icmp(uint32_t from, uint32_t to, uint8_t type, unsigned id) {
    ip(IP_PROTO_ICMP, from, to, 16);
    pkt[20] = type;
    put16(pkt + 24, id);
    sum_icmp();
}

// An error about our echo request to `to`.
static void icmp_error(uint32_t from, uint32_t us, uint32_t to, unsigned id) {
    uint8_t quote[28];
    icmp(us, to, ICMP_ECHO, id);
    memcpy(quote, pkt, 28);
    ip(IP_PROTO_ICMP, from, us, 36);
    pkt[20] = ICMP_DUR;
    pkt[21] = 1;
    memcpy(pkt + 28, quote, 28);
    sum_icmp();
}

// Give the packet to lwIP, in buffers of `piece` bytes. Returns how many it sent on n.
static int receive_in(struct netif *n, size_t piece, size_t padding) {
    struct pbuf *p = NULL;
    size_t all = pkt_len + padding;
    for (size_t at = 0; at < all; at += piece) {
        size_t len = all - at < piece ? all - at : piece;
        struct pbuf *q = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
        CHECK(q != NULL);
        if (!q)
            break;
        pbuf_take(q, pkt + at, (u16_t)len);
        if (p)
            pbuf_cat(p, q);
        else
            p = q;
    }
    out_wifi.n = out_wg.n = out_ap.n = 0;
    if (ip4_input(p, n) != ERR_OK)
        pbuf_free(p);
    CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 0);       // nothing is kept
    int here = sent_on(n)->n;
    CHECK_EQ(out_wifi.n + out_wg.n + out_ap.n, here);           // nor answered on another one
    return here;
}

static int receive(struct netif *n) {
    return receive_in(n, 600, 0);
}

static const uint8_t *answer(const struct netif *n) {
    return sent_on(n)->ip;
}

// --- rules --------------------------------------------------------------------------------------

static void policy(bool open, const char *rule) {
    fw_set_t s = {.open = {open, open}, .ssh_port = 22};
    if (rule)
        CHECK(!fw_rule_parse(&s.rule[s.rules++], rule));
    fw_in_use(&s);
    now_ms += 1000;                         // the limits are full
}

static bool is_reset(const uint8_t *b, uint32_t to, uint32_t seq, uint32_t ack) {
    return b[9] == IP_PROTO_TCP && (b[33] & TCP_RST) && get32(b + 16) == to &&
           get32(b + 24) == seq && get32(b + 28) == ack;
}

// It quotes pkt.
static bool is_unreachable(const uint8_t *b, uint32_t from, uint8_t code) {
    size_t quote = pkt_len < 28 ? pkt_len : 28;
    return b[9] == IP_PROTO_ICMP && b[20] == ICMP_DUR && b[21] == code &&
           (size_t)(b[2] << 8 | b[3]) == 28 + quote &&
           get32(b + 12) == from && get32(b + 16) == get32(pkt + 12) &&
           !inet_chksum(b + 20, (u16_t)(8 + quote)) && !memcmp(b + 28, pkt, quote);
}

static const struct {
    struct netif *n;
    uint32_t us, them;
} sides[] = {{&wifi, US, THEM}, {&wg, WG_US, WG_THEM}};
#define EACH_SIDE for (unsigned i = 0; i < 2; i++)
#define SIDE struct netif *n = sides[i].n; const uint32_t us = sides[i].us, them = sides[i].them

static struct tcp_pcb *listener, *accepted, *connected;
static int got_data;

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (p) {
        got_data += p->tot_len;
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
    }
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    accepted = pcb;
    tcp_recv(pcb, on_recv);
    return ERR_OK;
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    connected = pcb;
    return ERR_OK;
}

// What every host may send that the board has begun nothing of.
#define STRANGERS 8
static void stranger(unsigned k, uint32_t us, uint32_t them) {
    switch (k) {
    case 0: tcp(them, us, 4000, 22, TCP_SYN, 100, 0, 0); break;
    case 1: tcp(them, us, 4000, 23, TCP_SYN, 100, 0, 0); break;
    case 2: tcp(them, us, 4000, 22, TCP_ACK, 100, 77, 5); break;
    case 3: icmp(them, us, ICMP_ECHO, 9); break;
    case 4: udp(them, us, 4000, 4001); break;
    case 5: ip(47, them, us, 3); break;
    case 6: icmp(them, us, 13, 9); break;
    default: icmp_error(them, us, FAR, 9); break;
    }
}

// As lwIP answers by itself.
TEST(open_answers_as_before) {
    EACH_SIDE {
        SIDE;
        policy(true, NULL);
        const uint8_t *b = answer(n);
        stranger(0, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK_EQ(b[33], TCP_SYN | TCP_ACK);
        uint32_t isn = get32(b + 24);
        accepted = NULL;
        tcp(them, us, 4000, 22, TCP_ACK, 101, isn + 1, 7);
        got_data = 0;
        receive(n);
        CHECK(accepted != NULL);
        CHECK_EQ(got_data, 7);
        tcp_abort(accepted);
        stranger(1, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_reset(b, them, 0, 101));
        stranger(2, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_reset(b, them, 77, 105));
        stranger(3, us, them);
        CHECK_EQ(receive(n), i == 0 ? 0 : 1);   // Wi-Fi: its link address isn't known (rxpool.h)
        if (i)
            CHECK_EQ(b[20], ICMP_ER);
        stranger(4, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(b, us, ICMP_DUR_PORT));
        stranger(5, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(b, us, ICMP_DUR_PROTO));
        stranger(6, us, them);
        CHECK_EQ(receive(n), 0);
        stranger(7, us, them);
        CHECK_EQ(receive(n), 0);
    }
}

TEST(closed_says_nothing) {
    EACH_SIDE {
        SIDE;
        policy(false, NULL);
        fw_in_stats_t was = fw_in_stats(i);
        for (unsigned k = 0; k < STRANGERS; k++) {
            stranger(k, us, them);
            CHECK_EQ(receive(n), 0);
        }
        CHECK_EQ(fw_in_stats(i).dropped - was.dropped, STRANGERS);
        CHECK_EQ(fw_in_stats(i).refused, was.refused);
    }
    CHECK(tcp_active_pcbs == NULL);
}

TEST(reject_says_no) {
    EACH_SIDE {
        SIDE;
        policy(true, "reject any");
        const uint8_t *b = answer(n);
        size_t held = lwip_stats.mem.used;
        // The same resets and errors as lwIP's, and one for a ping.
        stranger(0, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_reset(b, them, 0, 101));
        stranger(2, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_reset(b, them, 77, 105));
        tcp(them, us, 4000, 22, TCP_ACK | TCP_FIN, 0xfffffffe, 5, 3);
        CHECK_EQ(receive(n), 1);
        CHECK(is_reset(b, them, 5, 2));
        stranger(3, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(b, us, 13));
        stranger(4, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(b, us, ICMP_DUR_PORT));
        stranger(5, us, them);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(b, us, ICMP_DUR_PROTO));
        stranger(6, us, them);
        CHECK_EQ(receive(n), 0);
        stranger(7, us, them);
        CHECK_EQ(receive(n), 0);
        tcp(them, us, 4000, 22, TCP_RST, 100, 0, 0);
        CHECK_EQ(receive(n), 0);
        icmp(them, i ? 0xffffffff : 0x0a0000ff, ICMP_ECHO, 9);      // to everyone: never
        CHECK_EQ(receive(n), 0);
        CHECK_EQ(lwip_stats.mem.used, held);
    }
    CHECK(tcp_active_pcbs == NULL);
}

// Each refusal counts for the rule it was, or for none; the log hears of what is for the board and opens something.
TEST(what_each_rule_refused) {
    EACH_SIDE {
        SIDE;
        fw_refused_t r;
        fw_set_t s = {.open = {true, true}, .ssh_port = 22};
        s.open[i] = false;
        CHECK(!fw_rule_parse(&s.rule[0], "allow ssh"));
        CHECK(!fw_rule_parse(&s.rule[1], "drop tcp"));
        CHECK(!fw_rule_parse(&s.rule[2], "reject udp"));
        s.rules = 3;
        fw_in_use(&s);
        fw_in_refused(&r);
        now_ms += 1000;
        CHECK(!fw_in_any_refused() && !fw_in_refused(&r));
        tcp(them, us, 4000, 23, TCP_SYN, 1, 0, 0);
        CHECK_EQ(receive(n), 0);
        CHECK(fw_in_any_refused() && fw_in_refused(&r));
        CHECK(r.n == 1 && r.rule == 1 && r.interface == i && r.protocol == FW_TCP && r.from == them);
        CHECK(r.from_port == 4000 && r.number == 23 && !r.before);
        CHECK(!fw_in_any_refused() && !fw_in_refused(&r));
        // A straggler, and what goes to everybody: counted only.
        tcp(them, us, 4000, 23, TCP_ACK | TCP_FIN, 1, 1, 0);
        CHECK_EQ(receive(n), 0);
        udp(them, i ? 0xffffffff : 0x0a0000ff, 5000, 137);
        CHECK_EQ(receive(n), 0);
        udp(them, 0xe00000fb, 5353, 5353);
        CHECK_EQ(receive(n), 0);
        CHECK(!fw_in_any_refused());
        CHECK_EQ(fw_in_refusals(1), 2);
        CHECK_EQ(fw_in_refusals(2), 2);
        // Answered refusals, then those over the limit, count alike.
        for (int k = 0; k < 15; k++) {
            udp(them, us, 5000, 9);
            CHECK_EQ(receive(n), k < 10);
        }
        CHECK_EQ(fw_in_refusals(2), 17);
        icmp(them, us, ICMP_ECHO, 9);
        CHECK_EQ(receive(n), 0);
        CHECK_EQ(fw_in_refusals(FW_NO_RULE + i), 1);
        CHECK(fw_in_refused(&r));
        CHECK(r.n == 16 && r.rule == -1 && r.protocol == FW_ICMP && r.number == ICMP_ECHO && !r.from_port);
        // No refusal: what is broken, from a wrong source, or let in with its answer over the limit.
        icmp(them, us, ICMP_ECHO, 9);
        pkt[10] ^= 1;
        CHECK_EQ(receive(n), 0);
        icmp(us, us, ICMP_ECHO, 9);
        CHECK_EQ(receive(n), 0);
        tcp(them, us, 4000, 22, TCP_ACK, 1, 1, 0);
        CHECK_EQ(receive(n), 0);
        CHECK_EQ(fw_in_refusals(0) + fw_in_refusals(FW_NO_RULE + i), 1);
        CHECK_EQ(fw_in_refusals(1) + fw_in_refusals(2), 19);
        CHECK(!fw_in_any_refused());
        // New rules: every number begins again, and the log's last one is of the rules before.
        udp(them, us, 5000, 9);
        CHECK_EQ(receive(n), 0);
        fw_in_use(&s);
        for (unsigned k = 0; k <= FW_NO_RULE + FW_INTERFACES; k++)
            CHECK_EQ(fw_in_refusals(k), 0);
        CHECK(fw_in_refused(&r) && r.before && r.rule == 2 && r.n == 1);
        // On an open interface without rules nothing is refused, though not every ping has its answer.
        policy(true, NULL);
        uint32_t limited = fw_in_stats(i).limited;
        for (int k = 0; k < 25; k++) {
            icmp(them, us, ICMP_ECHO, 9);
            receive(n);
        }
        CHECK_EQ(fw_in_stats(i).limited - limited, 5);
        CHECK_EQ(fw_in_refusals(FW_NO_RULE + i), 0);
        CHECK(!fw_in_any_refused());
    }
}

// Out of the interface the packet came in on, though the route to its sender is another.
TEST(refusals_go_back_where_it_came_from) {
    policy(true, "reject any");
    udp(FAR, WG_US, 4000, 4001);
    CHECK_EQ(receive(&wg), 1);
    CHECK(is_unreachable(out_wg.ip, WG_US, ICMP_DUR_PORT));
    tcp(FAR, WG_US, 4000, 23, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wg), 1);
    CHECK(is_reset(out_wg.ip, FAR, 0, 101));
}

// The board's own connections work on a closed interface, from the first answer to the last.
TEST(closed_lets_tcp_answers_in) {
    EACH_SIDE {
        SIDE;
        policy(false, NULL);
        const uint8_t *b = answer(n);
        struct tcp_pcb *c = tcp_new();
        tcp_recv(c, on_recv);
        ip_addr_t to;
        ip_addr_set_ip4_u32(&to, lwip_htonl(them));
        out_wifi.n = out_wg.n = 0;
        connected = NULL;
        CHECK_EQ(tcp_connect(c, &to, 443, on_connected), ERR_OK);
        unsigned port = (unsigned)(b[20] << 8 | b[21]);
        uint32_t isn = get32(b + 24);
        tcp(them, us, 443, port, TCP_SYN, 500, 0, 0);           // someone else's idea
        fw_in_stats_t was = fw_in_stats(i);
        receive(n);
        CHECK(!connected);
        CHECK_EQ(fw_in_stats(i).dropped - was.dropped, 1);
        tcp(them, us, 443, port, TCP_SYN | TCP_ACK, 500, isn + 1, 0);
        receive(n);
        CHECK(connected == c);
        got_data = 0;
        tcp(them, us, 443, port, TCP_ACK, 501, isn + 1, 100);
        receive(n);
        CHECK_EQ(got_data, 100);
        // Every one of the four values counts.
        tcp(them + 1, us, 443, port, TCP_ACK, 601, isn + 1, 100);
        CHECK_EQ(receive(n), 0);
        tcp(them, us, 444, port, TCP_ACK, 601, isn + 1, 100);
        CHECK_EQ(receive(n), 0);
        tcp(them, us, 443, port + 1, TCP_ACK, 601, isn + 1, 100);
        CHECK_EQ(receive(n), 0);
        CHECK_EQ(got_data, 100);
        // Closed by the board: the other side's end, and that end once more, in TIME_WAIT.
        CHECK_EQ(tcp_close(c), ERR_OK);
        tcp(them, us, 443, port, TCP_ACK | TCP_FIN, 601, isn + 2, 0);
        CHECK_EQ(receive(n), 1);
        CHECK(tcp_tw_pcbs != NULL);
        tcp(them, us, 443, port, TCP_ACK | TCP_FIN, 601, isn + 2, 0);
        CHECK_EQ(receive(n), 1);
        CHECK_EQ(b[33], TCP_ACK);
        tcp_abort(tcp_tw_pcbs);
    }
}

// Someone who was let in stays when the interface is closed, and no one else gets in.
TEST(a_connection_outlives_the_rule_that_let_it_in) {
    policy(false, "allow ssh from 10.0.0.2 on wifi");
    accepted = NULL;
    tcp(THEM, US, 4000, 22, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wifi), 1);
    uint32_t isn = get32(out_wifi.ip + 24);
    tcp(THEM, US, 4000, 22, TCP_SYN, 100, 0, 0);        // our answer was lost: again
    CHECK_EQ(receive(&wifi), 1);
    tcp(THEM, US, 4000, 22, TCP_ACK, 101, isn + 1, 0);
    receive(&wifi);
    CHECK(accepted != NULL);
    tcp(THEM + 1, US, 4000, 22, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wifi), 0);
    policy(false, NULL);
    got_data = 0;
    tcp(THEM, US, 4000, 22, TCP_ACK, 101, isn + 1, 9);
    receive(&wifi);
    CHECK_EQ(got_data, 9);
    tcp(THEM, US, 4001, 22, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wifi), 0);
    tcp_abort(accepted);
}

// A client on n is let in and stays.
static struct tcp_pcb *visitor(struct netif *n, uint32_t us, uint32_t them, unsigned port) {
    accepted = NULL;
    tcp(them, us, port, 22, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(n), 1);
    tcp(them, us, port, 22, TCP_ACK, 101, get32((n == &wifi ? out_wifi : out_wg).ip + 24) + 1, 0);
    receive(n);
    CHECK(accepted != NULL);
    return accepted;
}

static unsigned ended;
static void on_end(void *arg, err_t err) {
    (void)err;
    ended |= (unsigned)(uintptr_t)arg;
}

// `fw close`: who wouldn't be let in now goes, everyone else stays, and what the board began too.
TEST(close_ends_what_is_refused_now) {
    policy(true, NULL);
    struct tcp_pcb *c[4] = {visitor(&wifi, US, THEM, 4000), visitor(&wifi, US, THEM + 1, 4000),
                            visitor(&wg, WG_US, WG_THEM, 4000), tcp_new()};
    ip_addr_t far = IPADDR4_INIT(lwip_htonl(THEM));
    CHECK_EQ(tcp_connect(c[3], &far, 443, on_connected), ERR_OK);
    for (unsigned i = 0; i < 4; i++) {
        tcp_arg(c[i], (void *)(uintptr_t)(1u << i));
        tcp_err(c[i], on_end);
    }
    CHECK_EQ(fw_in_close(), 0);
    policy(true, "drop ssh from 10.0.0.2");
    CHECK_EQ(fw_in_close(), 1);
    CHECK_EQ(ended, 1);
    CHECK_EQ(fw_in_close(), 0);
    policy(true, "reject ssh on wg");
    CHECK_EQ(fw_in_close(), 1);
    CHECK_EQ(ended, 5);
    CHECK_EQ(fw_in_interface(US), FW_WIFI);
    CHECK_EQ(fw_in_interface(WG_US), FW_WG);
    CHECK_EQ(fw_in_interface(THEM), FW_INTERFACES);
    CHECK_EQ(fw_in_interface(0), FW_INTERFACES);
    policy(false, NULL);
    CHECK_EQ(fw_in_close(), 1);
    CHECK_EQ(ended, 7);                                 // not the board's own
    tcp_abort(c[3]);
    // Two at once, and one whose address the board no longer has.
    policy(true, NULL);
    visitor(&wifi, US, THEM, 4000);
    visitor(&wifi, US, THEM + 1, 4000);
    visitor(&wg, WG_US, WG_THEM, 4000);
    ip4_addr_t had = *netif_ip4_addr(&wg), mask = *netif_ip4_netmask(&wg), none = {0};
    wg.ip_addr = (ip_addr_t)IPADDR4_INIT(0);
    CHECK_EQ(fw_in_interface(0), FW_INTERFACES);
    CHECK_EQ(fw_in_close(), 1);
    netif_set_addr(&wg, &had, &mask, &none);
    policy(false, NULL);
    CHECK_EQ(fw_in_close(), 2);
}

static int udp_got;
static void on_udp(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *a, u16_t port) {
    (void)arg;
    (void)pcb;
    (void)a;
    (void)port;
    udp_got++;
    pbuf_free(p);
}

TEST(closed_lets_udp_answers_in) {
    policy(false, NULL);
    struct udp_pcb *u = udp_new();
    udp_recv(u, on_udp, NULL);
    CHECK_EQ(udp_bind(u, IP_ADDR_ANY, 5353), ERR_OK);
    udp_got = 0;
    udp(FAR, US, 53, 5353);
    CHECK_EQ(receive(&wifi), 0);
    CHECK_EQ(udp_got, 1);
    fw_in_stats_t was = fw_in_stats(FW_WIFI);
    udp(FAR, US, 53, 5354);
    receive(&wifi);
    CHECK_EQ(udp_got, 1);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 1);
    ip_addr_t server;                       // connected: from that one only
    ip_addr_set_ip4_u32(&server, lwip_htonl(FAR));
    CHECK_EQ(udp_connect(u, &server, 53), ERR_OK);
    udp(FAR, US, 53, 5353);
    receive(&wifi);
    CHECK_EQ(udp_got, 2);
    was = fw_in_stats(FW_WIFI);
    udp(FAR, US, 54, 5353);
    CHECK_EQ(receive(&wifi), 0);
    udp(FAR + 1, US, 53, 5353);
    CHECK_EQ(receive(&wifi), 0);
    CHECK_EQ(udp_got, 2);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 2);
    udp_disconnect(u);
    udp_bind_netif(u, &wifi);               // the tunnel's own socket: not through the tunnel
    was = fw_in_stats(FW_WG);
    udp(WG_THEM, WG_US, 53, 5353);
    CHECK_EQ(receive(&wg), 0);
    CHECK_EQ(fw_in_stats(FW_WG).dropped - was.dropped, 1);
    udp_remove(u);
    ip_addr_t mine;                         // bound to one address
    ip_addr_set_ip4_u32(&mine, lwip_htonl(WG_US));
    u = udp_new();
    udp_recv(u, on_udp, NULL);
    CHECK_EQ(udp_bind(u, &mine, 5353), ERR_OK);
    was = fw_in_stats(FW_WIFI);
    udp(FAR, US, 53, 5353);
    CHECK_EQ(receive(&wifi), 0);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 1);
    udp(WG_THEM, WG_US, 53, 5353);
    receive(&wg);
    CHECK_EQ(udp_got, 3);
    udp_remove(u);
}

static bool our_ping(uint16_t id, uint32_t to) {
    return id == 0x77 && (!to || to == FAR);
}

static int raw_got;
static u8_t on_raw(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *a) {
    (void)arg;
    (void)pcb;
    (void)p;
    (void)a;
    raw_got++;
    return 0;
}

TEST(closed_lets_ping_answers_in) {
    policy(false, NULL);
    fw_in_pings(our_ping);
    struct raw_pcb *r = raw_new(IP_PROTO_ICMP);
    raw_recv(r, on_raw, NULL);
    raw_got = 0;
#define PING(packet, passes) do { packet; receive(&wifi); CHECK_EQ(raw_got, passes); raw_got = 0; } while (0)
    PING(icmp(FAR, US, ICMP_ER, 0x77), 1);
    PING(icmp(FAR, US, ICMP_ER, 0x78), 0);
    PING(icmp(FAR, US, ICMP_ECHO, 0x77), 0);
    PING(icmp_error(THEM, US, FAR, 0x77), 1);           // a router on the way
    PING(icmp_error(THEM, US, FAR, 0x78), 0);
    PING(icmp_error(THEM, US, FAR + 1, 0x77), 0);
    PING(icmp_error(THEM, US, FAR, 0x77); put32(pkt + 40, US + 1); sum_icmp(), 0);
    raw_remove(r);
    fw_in_pings(NULL);
    PING(icmp(FAR, US, ICMP_ER, 0x77), 0);
}

// Nobody gets to the other interface's address, or comes with an address that can't be.
TEST(addresses) {
    static const struct {
        struct netif *n;
        uint32_t from, to;
        bool ok;
    } all[] = {
        {&wifi, THEM, US, true},         {&wg, WG_THEM, WG_US, true},   {&wifi, FAR, US, true},
        {&wg, FAR, WG_US, true},         {&wifi, THEM, WG_US, false},   {&wg, WG_THEM, US, false},
        {&wifi, WG_THEM, US, false},     {&wg, THEM, WG_US, false},     {&wifi, THEM, FAR, false},
        {&wifi, US, US, false},          {&wg, WG_US, WG_US, false},    {&wifi, 0, US, false},
        {&wifi, 0xffffffff, US, false},  {&wifi, 0x0a0000ff, US, false}, {&wifi, 0xe0000001, US, false},
        {&wifi, 0x7f000001, US, false},  {&wifi, THEM, 0x7f000001, false}, {&wifi, THEM, 0, true},
        {&wifi, THEM, 0xffffffff, true}, {&wifi, THEM, 0x0a0000ff, true}, {&wifi, THEM, 0xe00000fb, true},
    };
    policy(true, NULL);
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        ip(IP_PROTO_ICMP, all[i].from, all[i].to, 16);
        pkt[20] = 13;                       // draws no answer: only dropped or not
        sum_icmp();
        fw_in_stats_t was = fw_in_stats(all[i].n == &wg);
        CHECK_EQ(receive(all[i].n), 0);
        if ((fw_in_stats(all[i].n == &wg).dropped == was.dropped) != all[i].ok)
            printf("address %zu\n", i);
        CHECK_EQ(fw_in_stats(all[i].n == &wg).dropped == was.dropped, all[i].ok);
    }
    struct netif other = {.name = {'x', 'x'}};          // one the filter doesn't know
    icmp(THEM, US, ICMP_ECHO, 1);
    out_wifi.n = out_wg.n = 0;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)pkt_len, PBUF_POOL);
    pbuf_take(p, pkt, (u16_t)pkt_len);
    CHECK(!fw_in(p, &other));
    CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 0);
}

TEST(broken_packets) {
    policy(true, NULL);
    tcp(THEM, US, 4000, 23, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive_in(&wifi, 600, 6), 1);             // padding is no data
    CHECK(is_reset(out_wifi.ip, THEM, 0, 101));
    pkt[10] ^= 1;
    CHECK_EQ(receive(&wifi), 0);
    tcp(THEM, US, 4000, 23, TCP_SYN, 100, 0, 0);
    memmove(pkt + 24, pkt + 20, 20);                    // options, all right otherwise
    memset(pkt + 20, 0, 4);
    pkt[0] = 0x46;
    pkt_len += 4;
    put16(pkt + 2, (unsigned)pkt_len);
    sum_ip();
    CHECK_EQ(receive(&wifi), 0);
    tcp(THEM, US, 4000, 23, TCP_SYN, 100, 0, 0);
    pkt[6] = 0x20;                                      // a first fragment
    sum_ip();
    CHECK_EQ(receive(&wifi), 0);
    for (size_t len = 1; len < 40; len++) {             // cut anywhere
        tcp(THEM, US, 4000, 23, TCP_SYN, 100, 0, 0);
        pkt_len = len;
        CHECK_EQ(receive(&wifi), 0);
    }
}

// In several buffers, cut anywhere: lwIP itself wants all of IP's header in the first.
TEST(packets_in_pieces) {
    policy(true, "reject any");
    for (size_t piece = 5; piece < 45; piece++) {
        now_ms += 1000;
        tcp(THEM, US, 4000, 22, TCP_ACK, 100, 77, 5);
        CHECK_EQ(receive_in(&wifi, piece, 0), piece >= 20);
        if (piece >= 20)
            CHECK(is_reset(out_wifi.ip, THEM, 77, 105));
    }
}

TEST(limits) {
    policy(true, NULL);
    int n = 0;
    fw_in_stats_t was = fw_in_stats(FW_WG), other = fw_in_stats(FW_WIFI);
    for (unsigned i = 0; i < 100; i++) {
        icmp(WG_THEM, WG_US, ICMP_ECHO, i);
        n += receive(&wg);
    }
    CHECK_EQ(n, 20);
    CHECK_EQ(fw_in_stats(FW_WG).limited - was.limited, 80);
    for (n = 0; n < 10; n++) {
        udp(WG_THEM, WG_US, 4000, 4001);
        CHECK_EQ(receive(&wg), 1);
    }
    tcp(WG_THEM, WG_US, 4000, 23, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wg), 0);
    tcp(THEM, US, 4000, 23, TCP_SYN, 100, 0, 0);        // each interface has its own
    CHECK_EQ(receive(&wifi), 1);
    now_ms += 100;
    CHECK_EQ(fw_in_stats(FW_WIFI).limited, other.limited);
    tcp(WG_THEM, WG_US, 4000, 23, TCP_SYN, 100, 0, 0);
    CHECK_EQ(receive(&wg), 1);
}

// The server's answers come before the board has an address, and are for one it hasn't yet.
TEST(closed_lets_dhcp_in) {
    policy(false, NULL);
    ip4_addr_t none = {0}, had = *netif_ip4_addr(&wifi), mask = *netif_ip4_netmask(&wifi);
    const ip4_addr_t gw = *netif_ip4_gw(&wifi);
    netif_set_addr(&wifi, &none, &none, &none);
    udp_got = 0;
    fw_in_stats_t was = fw_in_stats(FW_WIFI);
    udp(THEM, 0x0a000032, 67, 68);
    receive(&wifi);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 1);    // no client: nobody asked
    CHECK_EQ(dhcp_start(&wifi), ERR_OK);
    was = fw_in_stats(FW_WIFI);
    uint32_t received = lwip_stats.mib2.udpindatagrams;
    static const uint32_t to[] = {0x0a000032, 0xffffffff};
    for (unsigned i = 0; i < 2; i++) {
        udp(i ? WG_THEM : THEM, to[i], 67, 68);     // of the tunnel's subnet too
        receive(&wifi);
    }
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped, was.dropped);
    CHECK_EQ(lwip_stats.mib2.udpindatagrams - received, 2);
    udp(THEM, 0x0a000032, 66, 68);
    receive(&wifi);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 1);
    was = fw_in_stats(FW_WG);
    udp(WG_THEM, 0x0a000032, 67, 68);
    receive(&wg);
    CHECK_EQ(fw_in_stats(FW_WG).dropped - was.dropped, 1);
    dhcp_stop(&wifi);                                   // for a fixed address, as wifi.c does
    netif_set_addr(&wifi, &had, &mask, &gw);
    was = fw_in_stats(FW_WIFI);
    udp(THEM, US, 67, 68);
    CHECK_EQ(receive(&wifi), 0);
    CHECK_EQ(fw_in_stats(FW_WIFI).dropped - was.dropped, 1);
    dhcp_cleanup(&wifi);
}

// --- the board's own network (docs/design/access-point.md §5) -----------------------------------

static void own_network(bool open, const char *rule) {
    fw_set_t s = {.open = {true, true, open}, .ssh_port = 22};
    if (rule)
        CHECK(!fw_rule_parse(&s.rule[s.rules++], rule));
    fw_in_use(&s);
    now_ms += 1000;
}

static struct udp_pcb *server(uint16_t port) {
    struct udp_pcb *u = udp_new();
    CHECK_EQ(udp_bind(u, IP_ADDR_ANY, port), ERR_OK);
    udp_bind_netif(u, &ap);
    udp_recv(u, on_udp, NULL);
    fw_in_serves(u);
    udp_got = 0;
    return u;
}

static void dropped_on(struct netif *n, unsigned interface) {
    uint32_t was = fw_in_stats(interface).dropped;
    CHECK_EQ(receive(n), 0);
    CHECK_EQ(fw_in_stats(interface).dropped - was, 1);
}

// Its clients reach the board there and nowhere else, and only if it is open.
TEST(own_network_leads_nowhere) {
    static const uint32_t others[] = {US, WG_US, THEM, WG_THEM, FAR};
    own_network(false, NULL);
    for (unsigned k = 0; k < STRANGERS; k++) {
        stranger(k, AP_US, AP_THEM);
        dropped_on(&ap, FW_AP);
    }
    own_network(true, NULL);
    stranger(1, AP_US, AP_THEM);
    CHECK_EQ(receive(&ap), 1);
    CHECK(is_reset(answer(&ap), AP_THEM, 0, 101));
    for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        for (unsigned k = 0; k < STRANGERS; k++) {
            stranger(k, others[i], AP_THEM);        // for another address of the board's, or beyond
            dropped_on(&ap, FW_AP);
            stranger(k, AP_US, others[i]);          // from a source that isn't on this network
            dropped_on(&ap, FW_AP);
        }
    EACH_SIDE {                                     // nor do others reach it, or pass for its clients
        SIDE;
        stranger(0, AP_US, them);
        dropped_on(n, i);
        stranger(0, us, AP_THEM);
        dropped_on(n, i);
    }
}

// A socket that waits for one host's answer on this interface doesn't open it to that host's address.
TEST(own_network_and_a_tied_socket) {
    own_network(true, NULL);
    struct udp_pcb *u = udp_new();
    ip_addr_t far;
    ip_addr_set_ip4_u32(&far, lwip_htonl(FAR));
    CHECK_EQ(udp_bind(u, IP_ADDR_ANY, 5353), ERR_OK);
    udp_bind_netif(u, &ap);
    CHECK_EQ(udp_connect(u, &far, 53), ERR_OK);
    udp_recv(u, on_udp, NULL);
    udp_got = 0;
    udp(FAR, AP_US, 53, 5353);
    dropped_on(&ap, FW_AP);
    CHECK_EQ(udp_got, 0);
    udp_remove(u);
}

TEST(own_network_dns) {
    struct udp_pcb *u = server(53);
    own_network(false, NULL);
    udp(AP_THEM, AP_US, 4000, 53);
    dropped_on(&ap, FW_AP);                         // a server isn't one who waits for an answer
    own_network(false, "allow dns on ap");
    udp(AP_THEM, AP_US, 4000, 53);
    CHECK_EQ(receive(&ap), 0);
    CHECK_EQ(udp_got, 1);
    own_network(true, "drop dns on ap");
    udp(AP_THEM, AP_US, 4000, 53);
    dropped_on(&ap, FW_AP);
    own_network(true, NULL);
    EACH_SIDE {                                     // it is bound to its own network
        SIDE;
        udp(them, us, 4000, 53);
        CHECK_EQ(receive(n), 1);
        CHECK(is_unreachable(answer(n), us, 3));
        udp(them, AP_US, 4000, 53);
        dropped_on(n, i);
    }
    CHECK_EQ(udp_got, 1);
    udp_remove(u);
}

TEST(own_network_dhcp) {
    own_network(true, NULL);
    udp(0, 0xffffffff, 68, 67);
    dropped_on(&ap, FW_AP);                         // no server: a source that is none
    struct udp_pcb *u = server(67);
    udp(0, 0xffffffff, 68, 67);
    CHECK_EQ(receive(&ap), 0);
    CHECK_EQ(udp_got, 1);
    udp(0, 0xffffffff, 69, 67);
    dropped_on(&ap, FW_AP);
    udp(0, AP_US, 68, 67);
    dropped_on(&ap, FW_AP);
    udp(FAR, 0xffffffff, 68, 67);                   // only 0.0.0.0 skips the check
    dropped_on(&ap, FW_AP);
    struct udp_pcb *other = udp_new();              // and only to that server
    CHECK_EQ(udp_bind(other, IP_ADDR_ANY, 53), ERR_OK);
    udp_bind_netif(other, &ap);
    fw_in_serves(other);
    udp(0, 0xffffffff, 68, 53);
    dropped_on(&ap, FW_AP);
    udp_remove(other);
    udp_bind_netif(u, NULL);                        // on `ap` only, wherever the server listens
    EACH_SIDE {
        udp(0, 0xffffffff, 68, 67);
        dropped_on(sides[i].n, i);
    }
    udp_bind_netif(u, &ap);
    own_network(false, NULL);
    udp(0, 0xffffffff, 68, 67);
    dropped_on(&ap, FW_AP);
    own_network(true, "drop dhcp on ap");
    udp(0, 0xffffffff, 68, 67);
    dropped_on(&ap, FW_AP);
    own_network(false, "allow dhcp on ap");
    udp(0, 0xffffffff, 68, 67);
    CHECK_EQ(receive(&ap), 0);
    udp(AP_THEM, AP_US, 68, 67);                    // a client that renews has an address
    CHECK_EQ(receive(&ap), 0);
    CHECK_EQ(udp_got, 3);
    udp_remove(u);
}

// --- for other hosts ----------------------------------------------------------------------------

#define LAN     0x0a000009u                 // a host on Wi-Fi

// Give pkt to lwIP on `in`. Returns how many came out of `out`; the other two sent nothing.
static int through(struct netif *in, struct netif *to) {
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)pkt_len, PBUF_POOL);
    pbuf_take(p, pkt, (u16_t)pkt_len);
    out_wifi.n = out_wg.n = out_ap.n = 0;
    if (ip4_input(p, in) != ERR_OK)
        pbuf_free(p);
    CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 0);
    int n = sent_on(to)->n;
    CHECK_EQ(out_wifi.n + out_wg.n + out_ap.n, n);
    return n;
}

static void lost(struct netif *in, unsigned i) {
    uint32_t dropped = fw_in_stats(i).dropped, passed = fw_in_passed(i);
    CHECK_EQ(through(in, in), 0);
    CHECK_EQ(fw_in_stats(i).dropped, dropped + 1);
    CHECK_EQ(fw_in_passed(i), passed);
}

// pkt went out of n, but for its time to live and checksum.
static bool same_but_ttl(const struct netif *n) {
    const uint8_t *b = answer(n);
    return sent_on(n)->len == pkt_len && b[8] == pkt[8] - 1 && !inet_chksum(b, 20) && !memcmp(b, pkt, 8) && b[9] == pkt[9] &&
           !memcmp(b + 12, pkt + 12, pkt_len - 12);
}

static void forwarding(const char *rule) {
    own_network(true, rule);
    fw_in_forward(true);
}

TEST(nothing_is_passed_on_unasked) {
    forwarding("allow any to any");
    fw_in_forward(false);
    tcp(AP_THEM, LAN, 4000, 22, TCP_SYN, 1, 0, 0);
    lost(&ap, FW_AP);
    tcp(LAN, AP_THEM, 4000, 22, TCP_SYN, 1, 0, 0);
    lost(&wifi, FW_WIFI);
}

TEST(passed_on) {
    forwarding(NULL);
    uint32_t n = fw_in_passed(FW_AP);
    tcp(AP_THEM, LAN, 4000, 22, TCP_SYN, 1, 0, 0);
    CHECK(through(&ap, &wifi) == 1 && same_but_ttl(&wifi));
    CHECK_EQ(fw_in_passed(FW_AP), n + 1);
    tcp(LAN, AP_THEM, 22, 4000, TCP_SYN | TCP_ACK, 5, 2, 0);
    CHECK(through(&wifi, &ap) == 1 && same_but_ttl(&ap));
    tcp(AP_THEM, LAN, 4000, 22, TCP_ACK | TCP_PSH, 2, 6, 200);
    CHECK(through(&ap, &wifi) == 1 && same_but_ttl(&wifi));
    udp(AP_THEM, FAR, 5000, 53);                    // by the default route
    CHECK(through(&ap, &wifi) == 1 && same_but_ttl(&wifi));
    udp(FAR, AP_THEM, 53, 5000);
    CHECK(through(&wifi, &ap) == 1 && same_but_ttl(&ap));
    icmp(AP_THEM, LAN, ICMP_ECHO, 9);
    CHECK_EQ(through(&ap, &wifi), 1);
    icmp(LAN, AP_THEM, ICMP_ER, 9);
    CHECK_EQ(through(&wifi, &ap), 1);
    tcp(LAN, AP_THEM, 4000, 22, TCP_SYN, 1, 0, 0);
    lost(&wifi, FW_WIFI);
    udp(LAN, AP_THEM, 53, 5000);
    lost(&wifi, FW_WIFI);
    for (unsigned ttl = 0; ttl < 256; ttl += ttl < 2 ? 1 : 11) {    // the checksum each time
        tcp(AP_THEM, LAN, 4000, 22, TCP_ACK, 1, 1, 0);
        pkt[8] = (uint8_t)ttl;
        sum_ip();
        if (ttl > 1)
            CHECK(through(&ap, &wifi) == 1 && same_but_ttl(&wifi));
        else if (!ttl)
            lost(&ap, FW_AP);
    }
}

// What was to pass through counts for its rule, or for none; it isn't for the board, so the log says nothing.
TEST(passing_is_counted) {
    fw_refused_t r;
    forwarding("drop tcp 23 to any");
    fw_in_refused(&r);
    tcp(AP_THEM, LAN, 4000, 23, TCP_SYN, 1, 0, 0);
    lost(&ap, FW_AP);
    CHECK_EQ(fw_in_refusals(0), 1);
    tcp(LAN, AP_THEM, 4000, 22, TCP_SYN, 1, 0, 0);
    lost(&wifi, FW_WIFI);
    CHECK_EQ(fw_in_refusals(FW_NO_RULE + FW_WIFI), 1);
    tcp(AP_THEM, LAN, 4000, 22, TCP_ACK, 1, 1, 0);
    pkt[8] = 0;                                     // its time is up: no rule's doing
    sum_ip();
    lost(&ap, FW_AP);
    CHECK_EQ(fw_in_refusals(0) + fw_in_refusals(FW_NO_RULE + FW_AP), 1);
    CHECK(!fw_in_any_refused());
}

TEST(its_time_is_up) {
    forwarding(NULL);
    now_ms += 1000;
    udp(AP_THEM, LAN, 5000, 33434);
    pkt[8] = 1;
    sum_ip();
    CHECK_EQ(through(&ap, &ap), 1);
    const uint8_t *b = answer(&ap);
    CHECK(b[9] == IP_PROTO_ICMP && b[20] == ICMP_TE && get32(b + 12) == AP_US && get32(b + 16) == AP_THEM);
    icmp(AP_THEM, LAN, ICMP_ECHO, 9);
    pkt[8] = 1;
    sum_ip();
    CHECK_EQ(through(&ap, &ap), 0);                 // never about ICMP
}

TEST(openings_from_the_lan) {
    forwarding("allow tcp 22 from 10.0.0.9 to 192.168.4.2 on wifi");
    tcp(LAN, AP_THEM, 4000, 22, TCP_SYN, 1, 0, 0);
    CHECK(through(&wifi, &ap) == 1 && same_but_ttl(&ap));
    tcp(LAN + 1, AP_THEM, 4000, 22, TCP_SYN, 1, 0, 0);
    lost(&wifi, FW_WIFI);
    forwarding("reject tcp to any on wifi");
    now_ms += 1000;
    tcp(LAN, AP_THEM, 4000, 22, TCP_SYN, 100, 0, 0);
    CHECK_EQ(through(&wifi, &wifi), 1);             // as from the client itself
    CHECK(is_reset(answer(&wifi), LAN, 0, 101) && get32(answer(&wifi) + 12) == AP_THEM);
    forwarding("reject udp to any on ap");
    now_ms += 1000;
    udp(AP_THEM, LAN, 5000, 80);
    CHECK_EQ(through(&ap, &ap), 1);
    CHECK(is_unreachable(answer(&ap), AP_US, 13));
}

TEST(a_new_rule_ends_what_runs) {
    forwarding(NULL);
    udp(AP_THEM, LAN, 5000, 53);
    CHECK_EQ(through(&ap, &wifi), 1);
    udp(LAN, AP_THEM, 53, 5000);
    CHECK_EQ(through(&wifi, &ap), 1);
    own_network(true, "drop udp to any on ap");
    udp(LAN, AP_THEM, 53, 5000);
    lost(&wifi, FW_WIFI);
}

// With every rule in favour.
TEST(what_never_passes) {
    forwarding("allow any to any");
    static const uint32_t to[] = {US, WG_US, 0x0a0000ffu, 0x0a6300ffu, WG_THEM, 0xffffffffu, 0xe00000fbu, 0xf0000001u,
                                  0x7f000001u, 5, 0xa9fe0102u, AP_THEM + 1};
    for (unsigned i = 0; i < sizeof(to) / sizeof(to[0]); i++) {
        udp(AP_THEM, to[i], 5000, 5353);
        CHECK_EQ(through(&ap, &ap), 0);
        tcp(AP_THEM, to[i], 4000, 22, TCP_SYN, 1, 0, 0);
        CHECK_EQ(through(&ap, &ap), 0);
    }
    static const uint32_t from[] = {US, LAN, FAR, WG_THEM, AP_US, 0, 0xc0a804ffu, 0x7f000001u, 0xe0000001u, 0xffffffffu};
    for (unsigned i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
        udp(from[i], LAN + 1, 5000, 5353);
        lost(&ap, FW_AP);                           // a client in another's name
    }
    static const uint32_t in[] = {AP_THEM + 1, AP_US, WG_THEM, US, 0, 0x0a0000ffu, 0x7f000001u, 0xa9fe0102u};
    for (unsigned i = 0; i < sizeof(in) / sizeof(in[0]); i++) {
        udp(in[i], AP_THEM, 5000, 5353);
        lost(&wifi, FW_WIFI);
    }
    udp(LAN, 0xc0a804ffu, 5000, 5353);              // to all clients
    lost(&wifi, FW_WIFI);
    udp(LAN, AP_US, 5000, 5353);
    lost(&wifi, FW_WIFI);
    udp(LAN, FAR, 5000, 5353);                      // back out where it came from
    lost(&wifi, FW_WIFI);
    udp(WG_THEM, AP_THEM, 5000, 5353);              // the tunnel
    lost(&wg, FW_WG);
    udp(WG_THEM, LAN, 5000, 5353);
    lost(&wg, FW_WG);
    udp(AP_THEM, LAN, 68, 67);
    lost(&ap, FW_AP);
    udp(LAN, AP_THEM, 67, 68);
    lost(&wifi, FW_WIFI);
    ip(47, AP_THEM, LAN, 30);
    lost(&ap, FW_AP);
    tcp(AP_THEM, LAN, 4000, 22, TCP_ACK, 1, 1, 0);
    pkt[6] = 0x20;                                  // a fragment
    sum_ip();
    lost(&ap, FW_AP);
}

TEST(never_into_the_tunnel) {
    forwarding("allow any to any");
    route_table_t t = {.routes = 1, .fixed = {{.target = FW_WG}}};     // the default route
    route_out_use(&t);
    udp(AP_THEM, FAR, 5000, 53);
    lost(&ap, FW_AP);
    udp(AP_THEM, LAN, 5000, 53);                    // but the joined network itself
    CHECK_EQ(through(&ap, &wifi), 1);
    tcp(FAR, AP_THEM, 22, 4000, TCP_ACK, 1, 1, 0);  // an answer, or lwIP's error about this, would go in there
    lost(&wifi, FW_WIFI);
    pkt[8] = 1;
    sum_ip();
    lost(&wifi, FW_WIFI);
    route_out_use(&(route_table_t){0});
    netif_set_link_down(&wifi);
    udp(AP_THEM, LAN, 5000, 53);
    lost(&ap, FW_AP);
    netif_set_link_up(&wifi);
}

TEST(the_board_itself_as_before) {
    forwarding("allow ssh on ap");
    tcp(AP_THEM, AP_US, 4000, 22, TCP_SYN, 1, 0, 0);
    CHECK_EQ(receive(&ap), 1);
    CHECK_EQ(answer(&ap)[33], TCP_SYN | TCP_ACK);
    tcp(AP_THEM, AP_US, 4000, 22, TCP_RST, 2, 0, 0);
    receive(&ap);
    tcp(AP_THEM, US, 4000, 22, TCP_SYN, 1, 0, 0);   // its address on the other side
    lost(&ap, FW_AP);
    // A source that isn't the board's goes nowhere but as that packet did.
    ip4_addr_t from = {lwip_htonl(AP_THEM)}, to = {lwip_htonl(LAN)}, other = {lwip_htonl(LAN + 1)};
    udp(AP_THEM, LAN, 5000, 53);
    CHECK_EQ(through(&ap, &wifi), 1);
    CHECK(sos_ip4_route(&from, &other) != &wifi);
    tcp(AP_THEM, AP_US, 4000, 99, TCP_RST, 2, 0, 0);
    receive(&ap);
    CHECK(sos_ip4_route(&from, &to) != &wifi);
    fw_in_forward(false);
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    lwip_init();
    ip4_addr_t a, mask, gw;
    IP4_ADDR(&a, 10, 0, 0, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 10, 0, 0, 254);
    netif_add(&wifi, &a, &mask, &gw, NULL, wifi_init, ip4_input);
    netif_set_default(&wifi);
    IP4_ADDR(&a, 10, 99, 0, 1);
    ip4_addr_set_zero(&gw);
    netif_add(&wg, &a, &mask, &gw, NULL, wg_init, ip4_input);
    IP4_ADDR(&a, 192, 168, 4, 1);
    netif_add(&ap, &a, &mask, &a, NULL, wifi_init, ip4_input);      // its own gateway: the driver's
    struct tcp_pcb *l = tcp_new();
    CHECK_EQ(tcp_bind(l, IP_ADDR_ANY, 22), ERR_OK);
    listener = tcp_listen(l);
    tcp_accept(listener, on_accept);
    RUN(open_answers_as_before);
    RUN(closed_says_nothing);
    RUN(reject_says_no);
    RUN(what_each_rule_refused);
    RUN(refusals_go_back_where_it_came_from);
    RUN(closed_lets_tcp_answers_in);
    RUN(a_connection_outlives_the_rule_that_let_it_in);
    RUN(close_ends_what_is_refused_now);
    RUN(closed_lets_udp_answers_in);
    RUN(closed_lets_ping_answers_in);
    RUN(addresses);
    RUN(broken_packets);
    RUN(packets_in_pieces);
    RUN(limits);
    RUN(closed_lets_dhcp_in);
    RUN(own_network_leads_nowhere);
    RUN(own_network_and_a_tied_socket);
    RUN(own_network_dns);
    RUN(own_network_dhcp);
    RUN(nothing_is_passed_on_unasked);
    RUN(passed_on);
    RUN(passing_is_counted);
    RUN(its_time_is_up);
    RUN(openings_from_the_lan);
    RUN(what_never_passes);
    RUN(a_new_rule_ends_what_runs);
    RUN(never_into_the_tunnel);
    RUN(the_board_itself_as_before);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
