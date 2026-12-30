// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The routes (src/net/route_out.h) under the real lwIP from the SDK, built with config/lwipopts.h:
// which interface a packet leaves through and which gateway it asks for, and that what is to be lost
// never shows on Wi-Fi. src/net/route.c has its own test (test_route.c).

#include <stdbool.h>
#include <string.h>

#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/raw.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "net/ap_conf.h"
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

#define US      0xc0a80116u                 // 192.168.1.22 on Wi-Fi
#define GATEWAY 0xc0a80101u
#define ROUTER  0xc0a80102u                 // another one on the LAN
#define THEM    0xc0a80109u
#define WG_US   0x0a630002u                 // 10.99.0.2 in the tunnel
#define WG_THEM 0x0a630001u
#define FAR     0x08080808u

static struct netif wifi, wg;

// What was sent: IP packets into the tunnel; on Wi-Fi, whose hardware address is asked for (none is
// ever known here, so every packet for one host asks), and packets for all.
static struct {
    int wg, wifi_ip, arp;
    uint32_t wg_from, wg_to, arp_for;
} out;

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static err_t wifi_link(struct netif *n, struct pbuf *p) {
    uint8_t b[60] = {0};
    (void)n;
    pbuf_copy_partial(p, b, sizeof(b), 0);
    if (b[12] == 8 && b[13] == 6) {
        out.arp++;
        out.arp_for = get32(b + 38);
    } else {
        out.wifi_ip++;
    }
    return ERR_OK;
}

static err_t wg_output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    uint8_t b[20];
    (void)n;
    (void)to;
    pbuf_copy_partial(p, b, sizeof(b), 0);
    out.wg++;
    out.wg_from = get32(b + 12);
    out.wg_to = get32(b + 16);
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = wifi_link;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    n->hwaddr[0] = 2;
    n->flags = NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

static err_t wg_init(struct netif *n) {
    n->output = wg_output;
    n->mtu = 1420;
    n->name[0] = 'w';
    n->name[1] = 'g';
    return ERR_OK;
}

static ip4_addr_t address(uint32_t a) {
    return (ip4_addr_t){lwip_htonl(a)};
}

static void wifi_has(uint32_t us, uint32_t mask, uint32_t gateway) {
    ip4_addr_t a = address(us), m = address(mask), g = address(gateway);
    netif_set_addr(&wifi, &a, &m, &g);
}

static bool wg_there;
static void wg_on(bool on) {
    if (on && !wg_there) {
        ip4_addr_t a = address(WG_US), m = address(0xffffff00), none = {0};
        netif_add(&wg, &a, &m, &none, NULL, wg_init, ip4_input);
        netif_set_up(&wg);
        netif_set_link_up(&wg);
    } else if (!on && wg_there) {
        netif_remove(&wg);
    }
    wg_there = on;
}

static void forget(void) {
    etharp_cleanup_netif(&wifi);            // so that the next packet asks again
    memset(&out, 0, sizeof(out));
}

static void routes(const char *const *text, unsigned n) {
    route_table_t t = {0};
    for (unsigned i = 0; i < n; i++) {
        route_t r;
        CHECK(!route_parse(&r, text[i]));
        CHECK(route_put(&t, &r));
    }
    route_out_use(&t);
}
#define ROUTES(...) routes((const char *const[]){__VA_ARGS__},                                  \
                           sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *))

// Home, no static routes.
static void setup(void) {
    routes(NULL, 0);
    netif_set_up(&wifi);
    netif_set_link_up(&wifi);
    wifi_has(US, 0xffffff00, GATEWAY);
    wg_on(true);
    netif_set_default(NULL);                // as config/cyw43_sos.h does
    forget();
}

// A datagram from a socket with the address `from` (0: none of its own).
static err_t send_from(uint32_t from, uint32_t to) {
    struct udp_pcb *u = udp_new();
    ip_addr_t a = address(from), d = address(to);
    if (from)
        CHECK_EQ(udp_bind(u, &a, 0), ERR_OK);
    ip_set_option(u, SOF_BROADCAST);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 8, PBUF_RAM);
    memset(p->payload, 0, 8);
    forget();
    err_t e = udp_sendto(u, p, &d, 9);
    pbuf_free(p);
    udp_remove(u);
    return e;
}

// By Wi-Fi, asking for this host; into the tunnel; or lost, with nothing anywhere.
static void check_wifi(uint32_t from, uint32_t to, uint32_t asks) {
    CHECK_EQ(send_from(from, to), ERR_OK);
    CHECK_EQ(out.arp, 1);
    CHECK_EQ(out.arp_for, asks);
    CHECK_EQ(out.wg, 0);
}

static void check_wg(uint32_t from, uint32_t to) {
    CHECK_EQ(send_from(from, to), ERR_OK);
    CHECK_EQ(out.wg, 1);
    CHECK_EQ(out.wg_from, WG_US);
    CHECK_EQ(out.wg_to, to);
    CHECK_EQ(out.arp + out.wifi_ip, 0);
}

static void check_lost(uint32_t from, uint32_t to) {
    // Asked directly too: lwIP's UDP refuses a source that isn't the interface's by itself.
    const ip4_addr_t src = {lwip_htonl(from)}, dest = {lwip_htonl(to)};
    CHECK(!memcmp(sos_ip4_route(&src, &dest)->name, "no", 2));
    CHECK_EQ(send_from(from, to), ERR_RTE);
    CHECK_EQ(out.arp + out.wifi_ip + out.wg, 0);
}

static bool reaches(uint32_t to) {
    ip_addr_t a = address(to);
    return route_out_reaches(&a);
}

TEST(as_before) {
    setup();
    check_wifi(0, THEM, THEM);
    check_wifi(0, FAR, GATEWAY);
    check_wg(0, WG_THEM);
    CHECK(reaches(THEM) && reaches(FAR) && reaches(WG_THEM));
    CHECK_EQ(send_from(0, 0xffffffff), ERR_OK);         // to all: Wi-Fi, no question asked
    CHECK_EQ(out.wifi_ip, 1);
    CHECK_EQ(send_from(0, 0xe00000fb), ERR_OK);
    CHECK_EQ(out.wifi_ip, 1);
    check_lost(0, 0x7f000001);
    CHECK(!reaches(0x7f000001));
    check_wifi(0, 0xa9fe0505, 0xa9fe0505);
    wifi_has(US, 0xffffff00, 0);                        // no gateway
    check_wifi(0, 0xa9fe0505, 0xa9fe0505);
    check_lost(0, FAR);
    CHECK(!reaches(FAR) && reaches(THEM));
    check_wifi(0, THEM, THEM);
    CHECK_EQ(send_from(0, 0xe00000fb), ERR_OK);
    CHECK_EQ(out.wifi_ip, 1);
    setup();
    netif_set_link_down(&wifi);
    check_lost(0, FAR);
    check_lost(0, THEM);
    check_lost(US, THEM);
    CHECK(!reaches(FAR));
    check_wg(0, WG_THEM);
    netif_set_link_up(&wifi);
    netif_set_down(&wifi);
    check_lost(0, FAR);
    check_lost(US, THEM);
    setup();
    wifi_has(0, 0, 0);
    check_lost(0, FAR);
    wg_on(false);
    check_lost(0, WG_THEM);
}

// The interface that has the address, whatever the routes; and none for an address nobody has.
static err_t other_init(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = wifi_link;
    n->mtu = 1500;
    return ERR_OK;
}

// The board's own network: only its subnet, though the driver gives it a gateway.
TEST(own_network) {
    static struct netif ap;
    setup();
    ip4_addr_t us = address(0xc0a80401), mask = address(0xffffff00);
    netif_add(&ap, &us, &mask, &us, NULL, wifi_init, ip4_input);
    ap.name[0] = 'w';
    ap.name[1] = '1';
    netif_set_up(&ap);
    netif_set_link_up(&ap);
    CHECK_EQ(route_out_number(&ap), FW_AP);
    CHECK_EQ(route_out_number(&wifi), FW_WIFI);
    const ip4_addr_t none = {0}, far = address(FAR), client = address(0xc0a80402);
    CHECK(sos_ip4_route(&none, &client) == &ap);
    CHECK(sos_ip4_route(&us, &client) == &ap);
    CHECK(sos_ip4_route(&none, &far) == &wifi);
    check_wifi(0, FAR, GATEWAY);
    CHECK(reaches(0xc0a80402));
    netif_set_link_down(&wifi);
    CHECK(!reaches(FAR));
    check_lost(0, FAR);
    netif_remove(&ap);
    setup();
}

// An interface the rules don't know owns no address.
TEST(not_ours) {
    static struct netif other;
    ip4_addr_t us = {lwip_htonl(0xac100005)}, mask = {lwip_htonl(0xffffff00)}, none = {0};
    netif_add(&other, &us, &mask, &none, NULL, other_init, ip4_input);
    netif_set_up(&other);
    netif_set_link_up(&other);
    CHECK_EQ(route_out_number(&other), FW_INTERFACES);
    check_lost(0xac100005, THEM);
    netif_remove(&other);
}

TEST(by_its_own_address) {
    setup();
    ROUTES("default wg", "192.168.1.0/24 wg");
    check_wifi(US, FAR, GATEWAY);
    check_wifi(US, THEM, THEM);
    check_wg(0, FAR);
    check_wg(0, THEM);
    check_wg(WG_US, THEM);
    wg_on(false);
    check_lost(WG_US, FAR);
    check_lost(WG_US, WG_THEM);
    check_lost(0x0a000005, FAR);
    check_lost(0x0a000005, THEM);
    // The network gives Wi-Fi the tunnel's address: that is the tunnel's, in either order of the list.
    for (int i = 0; i < 2; i++) {
        wg_on(true);
        wifi_has(WG_US, 0xffffff00, 0x0a6300fe);
        check_wg(WG_US, FAR);
        check_wg(WG_US, WG_THEM);
        if (!i) {
            netif_remove(&wifi);            // to the front of the list
            ip4_addr_t none = {0};
            netif_add(&wifi, &none, &none, &none, NULL, wifi_init, ip4_input);
            netif_set_up(&wifi);
            netif_set_link_up(&wifi);
        }
    }
}

TEST(lost_and_not_on_wifi) {
    setup();
    ROUTES("default wg", "10.0.0.0/8 wg", "9.9.9.0/24 unreachable");
    check_wg(0, FAR);
    check_wg(0, 0x0a050505);
    check_lost(0, 0x09090909);
    netif_set_default(&wifi);                           // as the driver does: no difference
    wg_on(false);
    check_lost(0, FAR);
    check_lost(0, 0x0a050505);
    check_lost(0, WG_THEM);
    CHECK(!reaches(FAR) && !reaches(0x09090909) && reaches(THEM));
    check_wifi(0, THEM, THEM);
    // A netmask over the whole internet, and one over a part of it.
    static const uint32_t masks[] = {0, 0x80000000, 0xff000000, 0xffff0000};
    for (unsigned i = 0; i < 4; i++) {
        wifi_has(0x08080101, masks[i], 0x08080102);
        check_lost(0, FAR);
        wg_on(true);
        check_wg(0, FAR);
        wg_on(false);
    }
    // Saved routes that can't be read.
    setup();
    route_table_t t = {.unread = true};
    route_out_use(&t);
    check_lost(0, FAR);
    check_wifi(0, THEM, THEM);
    check_wifi(US, FAR, GATEWAY);
}

TEST(other_gateways) {
    setup();
    ROUTES("172.16.0.0/12 192.168.1.2", "7.7.7.0/24 wifi", "default wg", "172.20.0.0/16 192.168.7.2");
    check_wifi(0, 0xac100101, ROUTER);
    check_wifi(US, 0xac100101, ROUTER);
    check_wifi(0, 0x07070707, GATEWAY);
    check_lost(0, 0xac140101);                          // its gateway is on another network
    check_wifi(US, 0xac140101, GATEWAY);                // an answer goes back as it came
    wifi_has(US, 0xffffff00, 0);
    check_lost(0, 0x07070707);
    check_wifi(0, 0xac100101, ROUTER);
    // Holes in a netmask: the bits before the first one count, for the routes at least.
    wifi_has(US, 0xffff00ff, GATEWAY);
    CHECK_EQ(route_out_find(0xc0a80909).prefix, 16);
}

// --- TCP ----------------------------------------------------------------------------------------

// The station keeps its address when its network is out of reach. The board's own network must have others
// then too: a client's packets would count as from the wrong side.
TEST(an_address_without_a_link) {
    static settings_network_t net;          // its address left to the board
    setup();
    wifi_has(0xc0a80414, 0xffffff00, 0xc0a80401);       // 192.168.4.20: where it would go
    for (int link = 1; link >= 0; link--) {
        if (!link)
            netif_set_link_down(&wifi);
        ap_joined_t j = {0};
        CHECK(route_out_subnet(&wifi, &j.address, &j.prefix));
        CHECK(j.address == 0xc0a80414 && j.prefix == 24);
        uint32_t a = 0;
        uint8_t prefix = 0;
        CHECK(!ap_conf_place(&net, &j, &a, &prefix));
        CHECK(a && a >> 8 != 0xc0a804);
        CHECK(ap_conf_clash(&net, &j, 0xc0a80401, 24, false) != NULL);
    }
    wifi_has(0, 0, 0);
    ap_joined_t j;
    CHECK(!route_out_subnet(&wifi, &j.address, &j.prefix));
    setup();
}

static int errors;
static void on_error(void *arg, err_t e) {
    (void)arg;
    (void)e;
    errors++;
}

static struct tcp_pcb *connect_to(uint32_t to) {
    struct tcp_pcb *c = tcp_new();
    ip_addr_t a = address(to);
    tcp_err(c, on_error);
    forget();
    CHECK_EQ(tcp_connect(c, &a, 443, NULL), ERR_OK);
    return c;
}

static void wait_s(unsigned s) {
    for (unsigned i = 0; i < 4 * s; i++) {
        now_ms += 250;
        tcp_tmr();
    }
}

TEST(connections_stay_where_they_are) {
    setup();
    ROUTES("default wg");
    struct tcp_pcb *c = connect_to(FAR);
    CHECK_EQ(out.wg, 1);
    CHECK_EQ(lwip_ntohl(ip_2_ip4(&c->local_ip)->addr), WG_US);
    routes(NULL, 0);                                    // the default is Wi-Fi's now
    forget();
    wait_s(10);
    CHECK(out.wg > 0);
    CHECK_EQ(out.arp, 0);
    // The tunnel's interface goes: the connection ends, and says nothing on Wi-Fi.
    errors = 0;
    forget();
    wg_on(false);
    CHECK_EQ(errors, 1);
    wait_s(10);
    CHECK_EQ(out.arp + out.wifi_ip, 0);
}

// lwIP takes the connection though there is no way: route_out_reaches() says so first.
TEST(no_route_for_a_connection) {
    setup();
    ROUTES("default wg");
    wg_on(false);
    CHECK(!reaches(FAR));
    struct tcp_pcb *c = connect_to(FAR);
    wait_s(10);
    CHECK_EQ(out.arp + out.wifi_ip + out.wg, 0);
    wg_on(true);
    wait_s(20);                                         // it goes on by the route, not by Wi-Fi
    CHECK(out.wg > 0);
    CHECK_EQ(out.wg_from, WG_US);
    CHECK_EQ(out.arp, 0);
    tcp_abort(c);
}

// --- coming in ----------------------------------------------------------------------------------

static uint8_t pkt[60];

static void put(uint8_t *p, uint32_t v) {
    v = lwip_htonl(v);
    memcpy(p, &v, 4);
}

static void receive(struct netif *n, uint8_t protocol, uint32_t from, uint32_t to, unsigned data) {
    pkt[0] = 0x45;
    pkt[1] = pkt[2] = 0;
    pkt[3] = (uint8_t)(20 + data);
    memset(pkt + 4, 0, 8);
    pkt[8] = 64;
    pkt[9] = protocol;
    put(pkt + 12, from);
    put(pkt + 16, to);
    u16_t c = inet_chksum(pkt, 20);
    memcpy(pkt + 10, &c, 2);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(20 + data), PBUF_POOL);
    pbuf_take(p, pkt, (u16_t)(20 + data));
    if (n->input(p, n) != ERR_OK)
        pbuf_free(p);
}

static void echo(struct netif *n, uint32_t from, uint32_t to) {
    memset(pkt + 20, 0, 40);
    pkt[20] = 8;
    u16_t c = inet_chksum(pkt + 20, 8);
    memcpy(pkt + 22, &c, 2);
    forget();
    receive(n, IP_PROTO_ICMP, from, to, 8);
}

static void syn(struct netif *n, uint32_t from, uint32_t to) {
    memset(pkt + 20, 0, 40);
    pkt[20] = 0x99;
    pkt[23] = 22;
    pkt[32] = 0x50;
    pkt[33] = TCP_SYN;
    pkt[34] = 0x20;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, 20, PBUF_RAM);
    pbuf_take(p, pkt + 20, 20);
    ip4_addr_t a = address(from), b = address(to);
    u16_t c = inet_chksum_pseudo(p, IP_PROTO_TCP, 20, &a, &b);
    memcpy(pkt + 36, &c, 2);
    pbuf_free(p);
    forget();
    receive(n, IP_PROTO_TCP, from, to, 20);
}

TEST(answers_go_back) {
    setup();
    ROUTES("default wg", "172.16.0.0/12 192.168.1.2");
    // SSH from behind the LAN's router, and through the other one, with a tunnel as default.
    syn(&wifi, FAR, US);
    CHECK_EQ(out.arp, 1);
    CHECK_EQ(out.arp_for, GATEWAY);
    CHECK_EQ(out.wg, 0);
    syn(&wifi, 0xac100101, US);
    CHECK_EQ(out.arp_for, ROUTER);
    syn(&wg, FAR, WG_US);
    CHECK_EQ(out.wg, 1);
    CHECK_EQ(out.wg_to, FAR);
    CHECK_EQ(out.arp, 0);
    // A ping: the hardware address asked for is the gateway's its answer will take.
    echo(&wifi, 0xac100101, US);
    CHECK_EQ(out.arp, 1);
    CHECK_EQ(out.arp_for, ROUTER);
    echo(&wifi, FAR, US);
    CHECK_EQ(out.arp_for, GATEWAY);
    echo(&wifi, THEM, US);
    CHECK_EQ(out.arp_for, THEM);
    echo(&wg, WG_THEM, WG_US);
    CHECK_EQ(out.wg, 1);
    while (tcp_active_pcbs)
        tcp_abort(tcp_active_pcbs);
}

// A packet whose way back is another interface doesn't come in.
TEST(where_a_packet_may_come_in) {
    setup();
    echo(&wg, THEM, WG_US);
    CHECK_EQ(out.wg + out.arp, 0);
    echo(&wifi, WG_THEM, US);
    CHECK_EQ(out.wg + out.arp, 0);
    netif_set_link_down(&wifi);                         // its network is still Wi-Fi's
    echo(&wg, THEM, WG_US);
    CHECK_EQ(out.wg + out.arp, 0);
    netif_set_link_up(&wifi);
    echo(&wifi, 0x0a050505, US);
    CHECK_EQ(out.arp, 1);
    ROUTES("10.0.0.0/8 wg");
    echo(&wifi, 0x0a050505, US);
    CHECK_EQ(out.wg + out.arp, 0);
    echo(&wg, 0x0a050505, WG_US);
    CHECK_EQ(out.wg, 1);
    wg_on(false);
    echo(&wifi, 0x0a050505, US);
    CHECK_EQ(out.arp, 0);
}

// But an answer to a socket tied to Wi-Fi does, from the host it asks (routing.md §5).
TEST(answers_to_a_tied_socket) {
    setup();
    ROUTES("10.0.0.0/8 wg");
    const uint32_t server = 0x0a050505;
    struct tcp_pcb *c = tcp_new();
    ip_addr_t a = address(server);
    tcp_err(c, on_error);
    tcp_bind_netif(c, &wifi);
    forget();
    CHECK_EQ(tcp_connect(c, &a, 443, NULL), ERR_OK);
    CHECK_EQ(out.arp_for, GATEWAY);
    CHECK_EQ(out.wg, 0);
    errors = 0;
    for (int turn = 0; turn < 3; turn++) {              // a refusal: another host's, by the tunnel, its own
        memset(pkt + 20, 0, 40);
        pkt[20] = 443 >> 8;
        pkt[21] = 443 & 255;
        pkt[22] = (uint8_t)(c->local_port >> 8);
        pkt[23] = (uint8_t)c->local_port;
        put(pkt + 28, c->snd_nxt);
        pkt[32] = 0x50;
        pkt[33] = TCP_RST | TCP_ACK;
        struct pbuf *p = pbuf_alloc(PBUF_RAW, 20, PBUF_RAM);
        const uint32_t from = turn ? server : server + 1, to = turn == 1 ? WG_US : US;
        ip4_addr_t f = address(from), t = address(to);
        pbuf_take(p, pkt + 20, 20);
        u16_t sum = inet_chksum_pseudo(p, IP_PROTO_TCP, 20, &f, &t);
        memcpy(pkt + 36, &sum, 2);
        pbuf_free(p);
        receive(turn == 1 ? &wg : &wifi, IP_PROTO_TCP, from, to, 20);
        CHECK_EQ(errors, turn == 2);
        if (errors)
            break;
    }
}

// A Wi-Fi network that claims the tunnel's DNS server doesn't get the lookups.
TEST(pinned) {
    setup();
    ROUTES("default wg");
    check_wifi(0, THEM, THEM);
    route_out_pin((const uint32_t[2]){THEM, 0});
    check_wg(0, THEM);
    echo(&wifi, THEM, US);
    CHECK_EQ(out.arp, 0);
    echo(&wg, THEM, WG_US);
    CHECK_EQ(out.wg, 1);
    wg_on(false);
    check_lost(0, THEM);
    route_out_pin((const uint32_t[2]){0});
    check_wifi(0, THEM, THEM);
}

TEST(which_has_the_default) {
    setup();
    CHECK_EQ(route_out_default(), FW_WIFI);
    ROUTES("default wg");
    CHECK_EQ(route_out_default(), FW_WG);
    ROUTES("default unreachable");
    CHECK_EQ(route_out_default(), FW_INTERFACES);
    ROUTES("default wg", "0.0.0.0/1 wifi", "128.0.0.0/1 wifi");
    CHECK_EQ(route_out_default(), FW_WIFI);
    ROUTES("0.0.0.0/1 wg", "128.0.0.0/1 wifi");
    CHECK_EQ(route_out_default(), FW_WIFI);
    CHECK(route_out_wifi() == &wifi);
    netif_set_link_down(&wifi);
    CHECK(!route_out_wifi());
    setup();
    wifi_has(0, 0, 0);
    CHECK(!route_out_wifi());
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    lwip_init();
    fw_open();
    ip4_addr_t none = {0};
    netif_add(&wifi, &none, &none, &none, NULL, wifi_init, ip4_input);
    struct tcp_pcb *l = tcp_new();
    CHECK_EQ(tcp_bind(l, IP_ADDR_ANY, 22), ERR_OK);
    l = tcp_listen_with_backlog(l, 5);
    RUN(as_before);
    RUN(by_its_own_address);
    RUN(own_network);
    RUN(not_ours);
    RUN(lost_and_not_on_wifi);
    RUN(other_gateways);
    RUN(an_address_without_a_link);
    RUN(connections_stay_where_they_are);
    RUN(no_route_for_a_connection);
    RUN(answers_go_back);
    RUN(where_a_packet_may_come_in);
    RUN(answers_to_a_tied_socket);
    RUN(pinned);
    RUN(which_has_the_default);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
