// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wg_if.c, the WireGuard tunnel as an lwIP interface, in the real lwIP with
// config/lwipopts.h: a Wi-Fi interface that keeps what is sent, and the tests' own peer
// (wg_peer.h) behind it. (tools/test/wg-interop.py runs it against Linux.)

#include "test.h"
#include "fw_open.h"
#include "net/wg_if.c"         // NOLINT(bugprone-suspicious-include): to see that keys are gone
#include "wg_lwip_port.h"
#include "wg_peer.h"

#include "lwip/dhcp.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip4.h"
#include "lwip/raw.h"
#include "lwip/stats.h"
#include "lwip/udp.h"

static uint64_t now;
u32_t sys_now(void) {
    return (u32_t)now;
}

static struct netif wifi;
static wg_peer_t peer;
static bool clock_ok;
static int clock_off;                       // s
static unsigned wakes;
static struct {
    size_t len;
    uint8_t ip[1600];                       // the whole IP packet
} sent[32];
static unsigned sent_n;

static err_t wifi_output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    (void)n;
    (void)to;
    CHECK(lwip_locked > 0);
    if (sent_n < 32) {
        sent[sent_n].len = p->tot_len;
        pbuf_copy_partial(p, sent[sent_n++].ip, 1600, 0);
    }
    return ERR_OK;
}

static err_t wifi_arp(struct netif *n, struct pbuf *p) {
    (void)n;
    (void)p;                                // the announcement of a new address
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = wifi_output;
    n->linkoutput = wifi_arp;
    n->hwaddr_len = 6;
    n->flags = NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    n->mtu = 1500;
    n->name[0] = 'w';
    n->name[1] = 'l';
    return ERR_OK;
}

static bool fake_random(void *ctx, uint8_t *out, size_t len) {
    static uint8_t n;
    (void)ctx;
    CHECK_EQ(lwip_locked, 0);               // no protocol work under lwIP's lock
    memset(out, ++n, len);
    return true;
}

static bool fake_clock(uint64_t *s, uint32_t *ns) {
    *s = (uint64_t)(1800000000 + clock_off) + now / 1000;
    *ns = 0;
    return clock_ok;
}

static void fake_wake(void) {
    wakes++;
}

static const wg_if_hooks_t hooks = {fake_random, NULL, fake_clock, fake_wake};
static wg_if_config_t conf;

static void wifi_address(unsigned a, unsigned b, unsigned c, unsigned d) {
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip, a, b, c, d);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, a, b, c, 1);
    netif_set_addr(&wifi, &ip, &mask, &gw);
}

static void setup(void) {
    static bool started;
    if (!started) {
        ip4_addr_t none = {0};
        lwip_init();
        fw_open();
        netif_add(&wifi, &none, &none, &none, NULL, wifi_init, ip4_input);
        netif_set_default(&wifi);
        started = true;
    }
    wg_if_down();
    netif_set_up(&wifi);
    netif_set_link_up(&wifi);
    wifi_address(192, 168, 1, 50);
    wgp_init(&peer, 0x22, NULL);
    memset(&conf, 0, sizeof(conf));
    memset(conf.priv, 0x11, sizeof(conf.priv));
    memcpy(conf.peer_pub, peer.pub, sizeof(conf.peer_pub));
    IP4_ADDR(&conf.endpoint, 203, 0, 113, 7);
    conf.port = 51820;
    IP4_ADDR(&conf.addr, 10, 99, 0, 2);
    conf.prefix = 24;
    clock_ok = true;
    clock_off = 0;
    sent_n = 0;
    wakes = 0;
    now += 1000000;                         // nothing left over from the last test
}

static void up(void) {
    const char *err = wg_if_up(&conf, &hooks, &wifi, now);
    CHECK(!err);
    CHECK_EQ(lwip_locked, 0);
}

static wg_if_stats_t stats(void) {
    wg_if_stats_t s;
    wg_if_stats(&s, now);
    return s;
}

// The WireGuard message in what was sent last.
static uint8_t *sent_msg(unsigned i, size_t *len) {
    *len = sent[i].len - 28;
    CHECK_EQ(sent[i].ip[9], IP_PROTO_UDP);
    CHECK_MEM(sent[i].ip + 16, "\xcb\x00\x71\x07", 4);
    CHECK_EQ(sent[i].ip[22] << 8 | sent[i].ip[23], 51820);
    return sent[i].ip + 28;
}

// A UDP packet from the peer's address to the port we sent from.
static void from_network(const uint8_t *msg, size_t len, uint8_t last_octet) {
    static uint8_t b[1700];
    static uint8_t port[2];
    if (sent_n)
        memcpy(port, sent[0].ip + 20, 2);
    memset(b, 0, 28);
    b[0] = 0x45;
    b[2] = (uint8_t)((28 + len) >> 8);
    b[3] = (uint8_t)(28 + len);
    b[8] = 64;
    b[9] = IP_PROTO_UDP;
    memcpy(b + 12, "\xcb\x00\x71", 3);
    b[15] = last_octet;
    memcpy(b + 16, netif_ip4_addr(&wifi), 4);
    uint16_t c = inet_chksum(b, 20);
    memcpy(b + 10, &c, 2);
    b[20] = 51820 >> 8;
    b[21] = 51820 & 255;
    memcpy(b + 22, port, 2);
    b[24] = (uint8_t)((8 + len) >> 8);
    b[25] = (uint8_t)(8 + len);
    memcpy(b + 28, msg, len);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(28 + len), PBUF_POOL);
    CHECK(p != NULL);
    if (!p)
        return;
    pbuf_take(p, b, (u16_t)(28 + len));
    lwip_locked++;
    if (ip4_input(p, &wifi) != ERR_OK)
        pbuf_free(p);
    lwip_locked--;
}

static void drain(void) {
    for (int i = 0; i < 20 && wg_if_poll(now) == 0; i++) {
    }
    CHECK_EQ(lwip_locked, 0);
}

static void answer_handshake(void) {
    size_t n;
    uint8_t m[92];
    const uint8_t *init = sent_msg(sent_n - 1, &n);
    CHECK_EQ(n, 148);
    CHECK(wgp_initiation(&peer, init));
    wgp_response(&peer, m, 77, 0x33);
    from_network(m, sizeof(m), 7);
    drain();
    CHECK_EQ(stats().state, WG_IF_UP);
}

// An echo request inside the tunnel.
static size_t echo(uint8_t *p, const char *from, const char *to, size_t data) {
    memset(p, 0, 28 + data);
    p[0] = 0x45;
    p[2] = (uint8_t)((28 + data) >> 8);
    p[3] = (uint8_t)(28 + data);
    p[8] = 64;
    p[9] = IP_PROTO_ICMP;
    memcpy(p + 12, from, 4);
    memcpy(p + 16, to, 4);
    uint16_t c = inet_chksum(p, 20);
    memcpy(p + 10, &c, 2);
    p[20] = ICMP_ECHO;
    p[27] = 1;
    c = inet_chksum(p + 20, (u16_t)(8 + data));
    memcpy(p + 22, &c, 2);
    return 28 + data;
}

static uint64_t peer_counter;
static void inside(const uint8_t *p, size_t len) {
    uint8_t m[1600];
    from_network(m, wgp_data(&peer, m, peer_counter++, p, len), 7);
}

// Send a packet of our own to 10.99.0.1, as lwIP's users do.
static err_t send_inside(void) {
    ip4_addr_t to;
    IP4_ADDR(&to, 10, 99, 0, 1);
    struct pbuf *p = pbuf_alloc(PBUF_IP, 40, PBUF_RAM);
    memset(p->payload, 0x5a, 40);
    lwip_locked++;
    // Without a subnet it takes a route, which net/route_out.c would have.
    err_t e = conf.prefix == 32 ? ip4_output_if(p, NULL, &to, 64, 0, 253, &net.n)
                                : ip4_output(p, NULL, &to, 64, 0, 253);
    lwip_locked--;
    pbuf_free(p);
    return e;
}

static void up_and_connected(void) {
    up();
    peer_counter = 0;
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    answer_handshake();
    sent_n = 1;                             // keeps the port; the rest starts at 1
}

static void connected(void) {
    setup();
    up_and_connected();
}

#define PEER "\x0a\x63\x00\x01"
#define US   "\x0a\x63\x00\x02"

TEST(refusals) {
    setup();
    conf.prefix = 31;
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    conf.prefix = 7;
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    conf.prefix = 24;
    IP4_ADDR(&conf.addr, 10, 99, 0, 0);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    IP4_ADDR(&conf.addr, 10, 99, 0, 255);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    IP4_ADDR(&conf.addr, 10, 99, 0, 2);
    IP4_ADDR(&conf.endpoint, 10, 99, 0, 1);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    IP4_ADDR(&conf.endpoint, 203, 0, 113, 7);
    memset(conf.peer_pub, 0, 32);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    memcpy(conf.peer_pub, peer.pub, 32);
    CHECK_EQ(stats().state, WG_IF_DOWN);
    CHECK_EQ(wg_if_poll(now), UINT32_MAX);
    up();
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
}

TEST(first_packet_brings_the_session) {
    setup();
    up();
    CHECK_EQ(stats().state, WG_IF_IDLE);
    drain();
    CHECK_EQ(sent_n, 0);
    CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(wakes, 1);
    CHECK_EQ(wg_if_poll(now), 0);           // one X25519 a call
    CHECK_EQ(sent_n, 0);
    drain();
    CHECK_EQ(sent_n, 1);
    CHECK_EQ(stats().state, WG_IF_TRYING);
    CHECK_EQ(stats().port, sent[0].ip[20] << 8 | sent[0].ip[21]);
    answer_handshake();
    // The keepalive or the waiting packet opens the session; the packet is in one of them.
    size_t n;
    uint8_t out[64];
    bool found = false;
    CHECK(sent_n >= 2);
    for (unsigned i = 1; i < sent_n; i++) {
        const uint8_t *m = sent_msg(i, &n);
        CHECK(wgp_open(out, peer.recv, m[8], m + 16, n - 32, (const uint8_t *)"", 0));
        found = found || (n == 32 + 64 && out[9] == 253 && out[20] == 0x5a &&
                          !memcmp(out + 12, US PEER, 8));
    }
    CHECK(found);
    CHECK_EQ(stats().tx_packets, 1);
    CHECK_EQ(stats().tx_bytes, 60);
}

TEST(ping_from_the_peer) {
    connected();
    uint8_t p[1600], out[1600];
    static const size_t sizes[] = {0, 56, WG_IF_MTU - 28};
    for (unsigned i = 0; i < 3; i++) {
        size_t n, len = echo(p, PEER, US, sizes[i]);
        sent_n = 1;
        inside(p, len);
        drain();
        CHECK_EQ(sent_n, 2);
        const uint8_t *m = sent_msg(1, &n);
        uint64_t counter = m[8];
        CHECK(wgp_open(out, peer.recv, counter, m + 16, n - 32, (const uint8_t *)"", 0));
        CHECK_EQ(out[20], ICMP_ER);
        CHECK_EQ(out[2] << 8 | out[3], len);
        CHECK_MEM(out + 12, US PEER, 8);
    }
    CHECK_EQ(stats().rx_packets, 3);
    CHECK_EQ(stats().rx_bad, 0);
}

TEST(only_the_tunnels_addresses) {
    connected();
    uint8_t p[128];
    inside(p, echo(p, "\x08\x08\x08\x08", US, 8));              // not of the subnet
    inside(p, echo(p, PEER, "\xc0\xa8\x01\x32", 8));            // our Wi-Fi address
    inside(p, echo(p, PEER, "\x0a\x63\x00\xff", 8));            // broadcast
    inside(p, echo(p, US, US, 8));                              // from ourselves
    drain();
    CHECK_EQ(stats().rx_bad, 4);
    size_t len = echo(p, PEER, US, 8);
    p[3] = 200;                                                 // longer than it is
    inside(p, len);
    p[3] = 10;                                                  // shorter than its header
    inside(p, len);
    p[0] = 0x65;                                                // IPv6
    inside(p, len);
    p[0] = 0x44;                                                // a header too short
    inside(p, len);
    inside(p, 5);
    drain();
    CHECK_EQ(stats().rx_bad, 9);
    CHECK_EQ(stats().rx_packets, 0);
    CHECK_EQ(sent_n, 1);
}

// Behind the peer there may be more than the subnet, or no subnet at all.
TEST(networks_behind_the_peer) {
    uint8_t p[128];
    setup();
    conf.prefix = 32;
    conf.allowed_count = 1;
    IP4_ADDR(&conf.allowed[0].net, 8, 0, 0, 0);
    IP4_ADDR(&conf.allowed[0].mask, 255, 0, 0, 0);
    up_and_connected();
    inside(p, echo(p, "\x08\x08\x08\x08", US, 8));
    drain();
    CHECK_EQ(stats().rx_packets, 1);
    inside(p, echo(p, PEER, US, 8));                            // only our own address is ours
    inside(p, echo(p, "\x09\x08\x08\x08", US, 8));
    inside(p, echo(p, "\x08\x08\x08\x08", "\xc0\xa8\x01\x32", 8));
    inside(p, echo(p, US, US, 8));
    drain();
    CHECK_EQ(stats().rx_packets, 1);
    CHECK_EQ(stats().rx_bad, 4);
    conf.allowed[0].mask.addr = conf.allowed[0].net.addr = 0;   // all of the internet
    setup();
    conf.prefix = 32;
    conf.allowed_count = 1;
    up_and_connected();
    inside(p, echo(p, "\x09\x08\x08\x08", US, 8));
    drain();
    CHECK_EQ(stats().rx_packets, 1);
    inside(p, echo(p, "\xc0\xa8\x01\x09", US, 8));             // from Wi-Fi's own network: the filter's
    sent_n = 0;
    drain();
    CHECK_EQ(sent_n, 0);
}

TEST(strangers) {
    connected();
    uint8_t p[128], m[256], big[1500] = {4};
    size_t n = wgp_data(&peer, m, peer_counter, p, echo(p, PEER, US, 8));
    from_network(m, n, 8);                  // another address: never queued
    CHECK_EQ(stats().rx_bad, 0);
    CHECK_EQ(wg_if_poll(now), 250);
    from_network(big, 1460, 7);             // longer than any message
    from_network(big, 31, 7);
    CHECK_EQ(stats().rx_bad, 2);
    from_network(big, 1452, 7);             // rubbish of a good length
    drain();
    CHECK_EQ(stats().rx_bad, 3);
}

TEST(queues_fill) {
    connected();
    uint8_t p[128];
    size_t len = echo(p, PEER, US, 8);
    for (unsigned i = 0; i < WG_IF_RX + 3; i++)
        inside(p, len);
    CHECK_EQ(stats().rx_full, 3);
    drain();
    CHECK_EQ(stats().rx_packets, WG_IF_RX);
    inside(p, len);
    drain();
    CHECK_EQ(stats().rx_packets, WG_IF_RX + 1);

    connected();
    for (unsigned i = 0; i < WG_IF_TX; i++)
        CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(send_inside(), ERR_MEM);
    CHECK_EQ(stats().tx_full, 1);
    drain();
    CHECK_EQ(sent_n, 1 + WG_IF_TX);
    CHECK_EQ(send_inside(), ERR_OK);
}

TEST(waits_for_the_clock) {
    setup();
    clock_ok = false;
    conf.keepalive_s = 25;
    up();
    for (int i = 0; i < 1000; i++, now += 250)
        wg_if_poll(now);
    CHECK_EQ(sent_n, 0);
    CHECK_EQ(stats().state, WG_IF_NO_CLOCK);
    clock_ok = true;
    drain();
    CHECK_EQ(sent_n, 1);
    CHECK_EQ(stats().state, WG_IF_TRYING);
}

TEST(given_up_packets_are_dropped) {
    setup();
    up();
    CHECK_EQ(send_inside(), ERR_OK);
    for (int i = 0; i < 400; i++, now += 250)
        drain();
    CHECK(sent_n > 10);
    CHECK_EQ(stats().state, WG_IF_IDLE);
    sent_n = 0;
    drain();
    CHECK_EQ(sent_n, 0);
    for (unsigned i = 0; i < WG_IF_TX; i++)
        CHECK_EQ(send_inside(), ERR_OK);    // the old one is gone: there's room for all
}

TEST(wifi_goes_and_comes) {
    connected();
    netif_set_link_down(&wifi);
    CHECK_EQ(send_inside(), ERR_OK);        // still the tunnel's, not another interface's
    drain();
    CHECK_EQ(stats().state, WG_IF_NO_LINK);
    CHECK_EQ(sent_n, 1);
    netif_set_link_up(&wifi);
    drain();
    CHECK_EQ(sent_n, 1);                    // what was sent meanwhile isn't sent late
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 2);
    // The board's own network with them.
    static struct netif own;
    ip4_addr_t a, m;
    IP4_ADDR(&a, 10, 99, 0, 1);
    IP4_ADDR(&m, 255, 255, 0, 0);
    netif_add(&own, &a, &m, &a, NULL, wifi_init, ip4_input);
    own.name[0] = 'w';
    own.name[1] = '1';
    CHECK_EQ(stats().state, WG_IF_OVERLAP);
    netif_remove(&own);
    CHECK(stats().state != WG_IF_OVERLAP);
    // A network with the tunnel's own addresses.
    wifi_address(10, 99, 0, 60);
    CHECK_EQ(stats().state, WG_IF_OVERLAP);
    drain();
    CHECK_EQ(sent_n, 2);
}

static void over_wifi(const char *from, const char *to) {
    uint8_t b[64];
    size_t len = echo(b, from, to, 8);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
    pbuf_take(p, b, (u16_t)len);
    lwip_locked++;
    if (ip4_input(p, &wifi) != ERR_OK)
        pbuf_free(p);
    lwip_locked--;
}

static unsigned heard;
static u8_t hear(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *from) {
    (void)arg;
    (void)pcb;
    (void)from;
    heard++;
    pbuf_free(p);
    return 1;
}

// Does a packet over Wi-Fi reach us? (Not a ping: that would wait for ARP, net/rxpool.h.)
static bool heard_over_wifi(const char *from, const char *to) {
    uint8_t b[28];
    echo(b, from, to, 0);
    b[9] = 253;
    b[10] = b[11] = 0;
    uint16_t c = inet_chksum(b, 20);
    memcpy(b + 10, &c, 2);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, sizeof(b), PBUF_POOL);
    pbuf_take(p, b, sizeof(b));
    heard = 0;
    lwip_locked++;
    struct raw_pcb *raw = raw_new(253);
    CHECK(raw != NULL);
    raw_recv(raw, hear, NULL);
    if (ip4_input(p, &wifi) != ERR_OK)
        pbuf_free(p);
    raw_remove(raw);
    lwip_locked--;
    return heard == 1;
}

// A Wi-Fi network with the tunnel's addresses: the board must still be there for its hosts.
static void lan_works(const char *us) {
    sent_n = 0;
    CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(sent_n, 1);
    CHECK_EQ(sent[0].ip[9], 253);           // as it is, to the host on the LAN
    CHECK(heard_over_wifi(PEER, us));
}

TEST(a_wifi_network_with_the_same_addresses) {
    // It is there first.
    setup();
    wifi_address(10, 99, 0, 60);
    up();
    drain();
    CHECK_EQ(stats().state, WG_IF_OVERLAP);
    lan_works("\x0a\x63\x00\x3c");
    // Even our own address in the tunnel.
    wifi_address(10, 99, 0, 2);
    drain();
    lan_works(US);
    // It goes away: the tunnel's again.
    wifi_address(192, 168, 1, 50);
    drain();
    sent_n = 0;
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 1);
    answer_handshake();
    // It comes while the tunnel is up, and nothing of the peer's gets in meanwhile.
    peer_counter = 0;
    sent_n = 1;
    uint8_t p[64];
    size_t len = echo(p, PEER, US, 8);
    wifi_address(10, 99, 0, 60);
    inside(p, len);
    drain();
    CHECK_EQ(stats().rx_packets, 0);
    lan_works("\x0a\x63\x00\x3c");
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
}

// What a DHCP server at 10.99.0.1 says: 2 is an offer, 5 the lease.
static void dhcp_says(uint8_t what, uint8_t host, bool broadcast, const uint8_t xid[4]) {
    static const uint8_t options[] = {99, 130, 83, 99, 53, 1, 0, 54, 4, 10, 99, 0, 1,
                                      51, 4, 0, 0, 14, 16, 1, 4, 255, 255, 255, 0, 255};
    uint8_t m[328] = {0x45, 0, sizeof(m) >> 8, sizeof(m) & 255, [8] = 64, [9] = IP_PROTO_UDP};
    uint8_t *d = m + 28;
    memcpy(m + 12, PEER, 4);
    memcpy(m + 16, broadcast ? "\xff\xff\xff\xff" : US, 4);
    m[19] = broadcast ? 255 : host;
    uint16_t c = inet_chksum(m, 20);
    memcpy(m + 10, &c, 2);
    m[21] = 67;
    m[23] = 68;
    m[24] = (sizeof(m) - 20) >> 8;
    m[25] = (sizeof(m) - 20) & 255;
    d[0] = 2;
    d[1] = 1;
    d[2] = 6;
    memcpy(d + 4, xid, 4);
    memcpy(d + 16, US, 4);
    d[19] = host;
    memcpy(d + 28, wifi.hwaddr, 6);
    memcpy(d + 236, options, sizeof(options));
    d[242] = what;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, sizeof(m), PBUF_POOL);
    pbuf_take(p, m, sizeof(m));
    lwip_locked++;
    if (ip4_input(p, &wifi) != ERR_OK)
        pbuf_free(p);
    lwip_locked--;
}

// The board joins a network with the tunnel's addresses while the tunnel is on, as at every boot.
TEST(a_lease_with_the_same_addresses) {
    for (unsigned i = 0; i < 8; i++) {
        bool first = i & 1, broadcast = i & 2;
        uint8_t host = i & 4 ? 2 : 60;              // 2: even our own address in the tunnel
        ip4_addr_t none = {0};
        setup();
        if (first)                                  // else it still has the last network's
            netif_set_addr(&wifi, &none, &none, &none);
        CHECK(!wg_if_claim(&conf.addr, 24, &wifi));
        lwip_locked++;
        CHECK_EQ(dhcp_start(&wifi), ERR_OK);
        lwip_locked--;
        CHECK_EQ(sent_n, 1);
        uint8_t xid[4];
        memcpy(xid, sent[0].ip + 32, 4);
        dhcp_says(2, host, broadcast, xid);
        CHECK_EQ(sent_n, 2);                        // the request
        dhcp_says(5, host, broadcast, xid);
        CHECK_EQ(lwip_ntohl(netif_ip4_addr(&wifi)->addr), 0x0a630000u | host);
        wg_if_place();
        lan_works(host == 2 ? US : "\x0a\x63\x00\x3c");
        lwip_locked++;
        dhcp_release_and_stop(&wifi);
        dhcp_cleanup(&wifi);
        lwip_locked--;
    }
}

// Its subnet is the tunnel's before there is a tunnel, or memory for one.
TEST(claimed_before_it_is_up) {
    setup();
    CHECK(wg_if_claim(&conf.addr, 31, &wifi));
    CHECK(!wg_if_claim(&conf.addr, 24, &wifi));
    CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(sent_n, 0);
    over_wifi("\xc0\xa8\x01\x09", US);
    CHECK_EQ(sent_n, 0);
    wifi_address(10, 99, 0, 60);
    wg_if_place();
    lan_works("\x0a\x63\x00\x3c");
    wifi_address(192, 168, 1, 50);
    wg_if_place();
    sent_n = 0;
    CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(sent_n, 0);
    IP4_ADDR(&conf.endpoint, 10, 99, 0, 1);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));
    CHECK_EQ(send_inside(), ERR_OK);        // it can't start: still not in the clear
    CHECK_EQ(sent_n, 0);
    wg_if_down();
    CHECK(netif_list == &wifi && !wifi.next);
    CHECK_EQ(send_inside(), ERR_OK);
    CHECK_EQ(sent_n, 1);                    // off: an address like any other
}

// The main loop was away for longer than a handshake waits: the response counts all the same.
TEST(a_late_response_counts) {
    setup();
    up();
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 1);
    size_t n;
    uint8_t m[92];
    CHECK(wgp_initiation(&peer, sent_msg(0, &n)));
    wgp_response(&peer, m, 77, 0x33);
    now += 20000;
    from_network(m, sizeof(m), 7);
    drain();
    CHECK_EQ(stats().state, WG_IF_UP);
    CHECK_EQ(stats().tx_packets, 1);        // and what waited for it went out
}

// A refused response is told until a session comes up, not for good.
TEST(a_refused_response_is_forgotten) {
    setup();
    up();
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    size_t n;
    uint8_t m[92];
    CHECK(wgp_initiation(&peer, sent_msg(0, &n)));
    peer.psk[0] ^= 1;
    wgp_response(&peer, m, 77, 0x33);
    peer.psk[0] ^= 1;
    from_network(m, sizeof(m), 7);
    drain();
    CHECK_EQ(stats().bad_responses, 1);
    CHECK_EQ(stats().state, WG_IF_TRYING);
    answer_handshake();
    CHECK_EQ(stats().bad_responses, 0);
}

// After a long time without Wi-Fi the peer is called again, not given up at once.
TEST(wifi_away_for_long) {
    setup();
    up();
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 1);
    netif_set_link_down(&wifi);
    for (int i = 0; i < 400; i++, now += 250)
        drain();
    netif_set_link_up(&wifi);
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 2);
    CHECK_EQ(stats().state, WG_IF_TRYING);
    answer_handshake();
    CHECK_EQ(stats().tx_packets, 1);
}

// The keys of a session go when they are too old, Wi-Fi or not.
TEST(old_keys_go) {
    static const uint8_t zero[32];
    for (int away = 0; away < 3; away++) {
        connected();
        CHECK(memcmp(t->wg.current.send_key, zero, 32));
        if (away == 1)
            netif_set_link_down(&wifi);
        if (away == 2)
            wifi_address(10, 99, 0, 60);
        for (int i = 0; i < 4 * 600; i++, now += 250)
            drain();
        CHECK_MEM(t->wg.current.send_key, zero, 32);
        CHECK_MEM(t->wg.current.recv_key, zero, 32);
    }
}

// The time a handshake sends: it is inside the message, so from the state it is made of.
static uint64_t stamp_sent(void) {
    uint64_t s = 0;
    sent_n = 0;
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 1);
    for (int i = 0; i < 8; i++)
        s = s << 8 | t->wg.stamp[i];
    return s;
}

TEST(stamps_go_up_from_tunnel_to_tunnel) {
    setup();
    wg_if_forget();
    clock_off = 3600;
    up();
    uint64_t ahead = stamp_sent();
    clock_off = 0;                          // corrected
    wg_if_down();
    up();
    CHECK(stamp_sent() >= ahead);
    uint8_t last[12];
    memcpy(last, t->wg.stamp, 12);
    wg_if_down();
    up();                                   // one that sends nothing doesn't lose it
    wg_if_down();
    memset(conf.peer_pub, 0, 32);
    CHECK(wg_if_up(&conf, &hooks, &wifi, now));             // nor one that can't start
    memcpy(conf.peer_pub, peer.pub, 32);
    up();
    stamp_sent();
    CHECK(memcmp(t->wg.stamp, last, 12) > 0);
    wg_if_forget();
    CHECK_EQ(stats().state, WG_IF_DOWN);
    up();
    CHECK(stamp_sent() < ahead);            // another owner's: the clock's own time
}

TEST(junk_takes_no_place) {
    connected();
    uint8_t junk[92], p[64], m[256];
    static const struct {
        uint8_t type;
        size_t len;
    } kinds[] = {{0xee, 32}, {4, 32}, {2, 92}, {3, 64}, {1, 92}};
    wakes = 0;
    for (unsigned k = 0; k < 5; k++) {
        memset(junk, 0xee, sizeof(junk));
        junk[0] = kinds[k].type;
        junk[1] = junk[2] = junk[3] = 0;
        for (unsigned i = 0; i < 2 * WG_IF_RX; i++)
            from_network(junk, kinds[k].len, 7);
    }
    from_network(junk, 5, 7);
    CHECK_EQ(wakes, 0);
    CHECK_EQ(stats().rx_bad, 10 * WG_IF_RX + 1);
    size_t n = wgp_data(&peer, m, peer_counter++, p, echo(p, PEER, US, 8));
    from_network(m, n, 7);
    drain();
    CHECK_EQ(stats().rx_packets, 1);
    CHECK_EQ(stats().rx_full, 0);
}

// The peer restarted and knows no session: how long until the board calls (man wg says so).
TEST(the_peer_restarts) {
    for (int busy = 0; busy < 2; busy++) {
        setup();
        conf.keepalive_s = 25;
        up();
        drain();
        answer_handshake();
        uint64_t t0 = now;
        bool called = false;
        while (!called && now - t0 < 400000) {
            sent_n = 1;
            now += 250;
            if (busy && now - t0 == 1000)
                send_inside();
            drain();
            for (unsigned i = 1; i < sent_n; i++)
                called = called || sent[i].ip[28] == 1;
        }
        CHECK(called && now - t0 <= (busy ? 17000 : 150000));
    }
}

TEST(the_peer_moves) {
    connected();
    ip4_addr_t a;
    IP4_ADDR(&a, 203, 0, 113, 8);
    wg_if_set_endpoint(&a);
    CHECK_EQ(lwip_locked, 0);
    CHECK_EQ(send_inside(), ERR_OK);
    drain();
    CHECK_EQ(sent_n, 2);
    CHECK_MEM(sent[1].ip + 16, "\xcb\x00\x71\x08", 4);
    CHECK_EQ(sent[1].ip[22] << 8 | sent[1].ip[23], 51820);
    CHECK_MEM(sent[1].ip + 20, sent[0].ip + 20, 2);         // from the port it had
    uint8_t p[64], m[256];
    size_t n = wgp_data(&peer, m, peer_counter++, p, echo(p, PEER, US, 8));
    from_network(m, n, 7);                                  // the old address is a stranger's
    drain();
    CHECK_EQ(stats().rx_packets, 0);
    from_network(m, n, 8);                                  // the same session goes on
    drain();
    CHECK_EQ(stats().rx_packets, 1);
}

TEST(nothing_in_the_clear) {
    setup();
    up();
    for (int i = 0; i < 6; i++)
        send_inside();
    drain();
    for (unsigned i = 0; i < sent_n; i++)
        CHECK_EQ(sent[i].ip[9], IP_PROTO_UDP);
    CHECK_EQ(sent_n, 1);
}

// Whoever is on the Wi-Fi network can send to the tunnel's address without the key.
TEST(not_past_the_tunnel) {
    connected();
    over_wifi(PEER, US);
    over_wifi("\xc0\xa8\x01\x09", US);
    CHECK(!heard_over_wifi(PEER, US));
    CHECK(!heard_over_wifi(PEER, "\xc0\xa8\x01\x32"));     // as if from the peer
    CHECK(heard_over_wifi("\xc0\xa8\x01\x09", "\xc0\xa8\x01\x32"));
    drain();
    CHECK_EQ(sent_n, 1);                    // no answer, through the tunnel or past it
    CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
}

TEST(down_gives_everything_back) {
    connected();
    for (int i = 0; i < 20; i++) {
        wg_if_down();
        CHECK_EQ(stats().state, WG_IF_DOWN);
        CHECK_EQ(lwip_stats.memp[MEMP_UDP_PCB]->used, 0);
        CHECK(netif_list == &wifi && !wifi.next);
        CHECK_EQ(lwip_stats.memp[MEMP_PBUF_POOL]->used, 0);
        CHECK_EQ(lwip_stats.memp[MEMP_PBUF]->used, 0);
        up();
        send_inside();
        wg_if_poll(now);
    }
    wg_if_down();
    wg_if_down();
}

TEST_MAIN(RUN(refusals); RUN(first_packet_brings_the_session); RUN(ping_from_the_peer);
          RUN(only_the_tunnels_addresses); RUN(networks_behind_the_peer); RUN(strangers); RUN(queues_fill);
          RUN(waits_for_the_clock); RUN(given_up_packets_are_dropped); RUN(wifi_goes_and_comes);
          RUN(a_wifi_network_with_the_same_addresses); RUN(claimed_before_it_is_up);
          RUN(a_lease_with_the_same_addresses);
          RUN(a_late_response_counts); RUN(a_refused_response_is_forgotten); RUN(wifi_away_for_long);
          RUN(old_keys_go); RUN(stamps_go_up_from_tunnel_to_tunnel); RUN(junk_takes_no_place);
          RUN(the_peer_restarts);
          RUN(the_peer_moves); RUN(nothing_in_the_clear); RUN(not_past_the_tunnel);
          RUN(down_gives_everything_back); wg_if_down();)
