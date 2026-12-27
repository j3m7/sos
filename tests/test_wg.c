// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg.c: its settings, the wait for the network and the
// peer's address, a peer that moves. The interface (net/wg_if.h) and the board are stood in for.

#include <stdarg.h>

#include "test.h"

#include "core/board.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "lwip/dns.h"
#include "lwip/ip4.h"
#include "lwip/sys.h"
#include "net/resolve.h"
#include "net/dns_servers.h"
#include "net/route_out.h"
#include "net/wg.h"
#include "net/wifi.h"
#include "pico/cyw43_arch.h"
#include "time/timesync.h"

struct cyw43_stub cyw43_state;
u32_t sys_now(void) { return 5000; }
sys_prot_t sys_arch_protect(void) { return 0; }
void sys_arch_unprotect(sys_prot_t p) { (void)p; }
unsigned int sos_net_rand(void) { return 1; }
void sos_sntp_set_time(unsigned int s, unsigned int us) { (void)s; (void)us; }
void sos_sntp_get_time(unsigned int *s, unsigned int *us) { *s = *us = 0; }
unsigned int sos_tcp_isn(unsigned int a, unsigned short b, unsigned int c, unsigned short d) {
    return a ^ b ^ c ^ d;
}
int lwip_locked;
uint64_t fake_now = 1000000;

// --- the board -----------------------------------------------------------------------------------

static bool radio, network, clock_checked;
bool board_radio_ok(void) { return radio; }
bool wifi_up(void) { return network; }
bool timesync_clock_checked(void) { return clock_checked; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    (void)ctx;
    memset(o, 5, len);
    return true;
}
static int logs;
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    (void)fmt;
    logs++;
}
static settings_owner_gone_fn owner_gone;
void settings_on_owner_gone(settings_owner_gone_fn fn) { owner_gone = fn; }

static uint64_t due;
void loop_wake(uint32_t classes) { CHECK_EQ(classes, WAKE_NET); }
void loop_due(uint64_t at) {
    if (at < due)
        due = at;
}
void loop_due_now(void) { due = 0; }

// The settings, in memory.
static settings_identity_t identity;
static settings_network_t network_rec;
static const char *store_err;
const settings_identity_t *settings_identity(void) { return &identity; }
const settings_network_t *settings_network(void) { return &network_rec; }
const char *settings_unread(unsigned id) {
    CHECK_EQ(id, SETREC_NETWORK);
    return store_err;
}
const char *settings_network_change(settings_network_fn fn, void *arg) {
    return store_err ? store_err : fn(&network_rec, arg);
}
const char *settings_identity_change(settings_identity_fn fn, void *arg) {
    return store_err ? store_err : fn(&identity, arg);
}

// Lookups: answered at once, later, or refused.
static err_t dns_says;
static ip_addr_t dns_addr;
static int lookups;
static dns_found_callback dns_fn;
static void *dns_arg;
err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback fn, void *arg) {
    CHECK(lwip_locked > 0);
    CHECK(!strcmp(name, "vpn.example.org") || !strcmp(name, "203.0.113.7"));
    lookups++;
    dns_fn = fn;
    dns_arg = arg;
    if (dns_says == ERR_OK)
        *addr = dns_addr;
    return dns_says;
}
static void dns_answer(bool ok) {
    lwip_locked++;
    dns_fn("vpn.example.org", ok ? &dns_addr : NULL, dns_arg);
    lwip_locked--;
}

// The interface.
static bool up, claimed;
static int places;
static const char *up_err;
static wg_if_config_t given;
static wg_if_hooks_t given_hooks;
static int ups;
static ip4_addr_t moved;
static uint32_t poll_says = 250;
static wg_if_stats_t if_stats;
const char *wg_if_up(const wg_if_config_t *c, const wg_if_hooks_t *h, struct netif *wifi,
                     uint64_t now_ms) {
    CHECK(wifi == &cyw43_state.netif[0]);
    CHECK_EQ(now_ms, fake_now / 1000);
    CHECK(!up);
    ups++;
    given = *c;
    given_hooks = *h;
    up = !up_err;
    return up_err;
}
void wg_if_down(void) { up = claimed = false; }
static int forgets;
void wg_if_forget(void) {
    wg_if_down();
    forgets++;
}
const char *wg_if_claim(const ip4_addr_t *addr, uint8_t prefix, struct netif *wifi) {
    CHECK(wifi == &cyw43_state.netif[0]);
    CHECK_EQ(lwip_ntohl(addr->addr), 0x0a630002);
    CHECK_EQ(prefix, 24);
    claimed = true;
    return NULL;
}
void wg_if_place(void) { places++; }
void wg_if_set_endpoint(const ip4_addr_t *a) { moved = *a; }
uint32_t wg_if_poll(uint64_t now_ms) {
    CHECK_EQ(now_ms, fake_now / 1000);
    CHECK(up);
    return poll_says;
}
void wg_if_stats(wg_if_stats_t *s, uint64_t now_ms) {
    (void)now_ms;
    *s = if_stats;
}

// --- the tests -----------------------------------------------------------------------------------

static wg_conf_t conf;

static void fresh(void) {
    wg_off();
    radio = network = clock_checked = true;
    memset(&identity, 0, sizeof(identity));
    memset(&network_rec, 0, sizeof(network_rec));
    store_err = up_err = NULL;
    lookups = ups = logs = 0;
    dns_says = ERR_INPROGRESS;
    IP_ADDR4(&dns_addr, 203, 0, 113, 7);
    memset(&if_stats, 0, sizeof(if_stats));
    if_stats.state = WG_IF_IDLE;
    ip4_addr_set_any(&moved);
    conf = (wg_conf_t){.have_priv = true, .have_peer = true, .host = "vpn.example.org",
                       .port = 51821, .addr = {10, 99, 0, 2}, .prefix = 24, .keepalive_s = 25, .allowed_count = 1, .allowed = {{10, 0, 0, 0, 8}}};
    memset(conf.priv, 1, 32);
    memset(conf.peer_pub, 2, 32);
    fake_now += 1000000000;
}

static void save_conf(void) {
    CHECK(!wg_save(&conf) && !wg_save_private(conf.priv));
}

static void poll(void) {
    due = UINT64_MAX;
    wg_poll();
    CHECK_EQ(lwip_locked, 0);
}

static const char *waiting(void) {
    wg_status_t s;
    wg_status(&s);
    return s.waiting ? s.waiting : "";
}

static void running(void) {
    fresh();
    save_conf();
    CHECK(!wg_on());
    dns_says = ERR_OK;
    poll();
    CHECK(up);
    CHECK_EQ(given.allowed_count, 1);
    CHECK_EQ(lwip_ntohl(given.allowed[0].net.addr), 0x0a000000);
    CHECK_EQ(lwip_ntohl(given.allowed[0].mask.addr), 0xff000000);
}

TEST(load_and_save) {
    fresh();
    CHECK(!wg_has_own_key());
    wg_conf_t c;
    CHECK(!wg_load(&c));
    CHECK(!wg_conf_complete(&c));
    network_rec.routes = 1;
    save_conf();
    CHECK(!wg_load(&c));
    CHECK_MEM(&c, &conf, sizeof(c));
    CHECK_EQ(network_rec.routes, 1);            // another feature's stay
    store_err = "the saved network settings are damaged";
    CHECK(strstr(wg_load(&c), "damaged") && !c.have_priv);
    CHECK(strstr(wg_save(&conf), "damaged"));
    CHECK(strstr(wg_save_private(conf.priv), "damaged"));
}

static const char *put_conf(settings_network_t *net, void *arg) {
    wg_conf_put(arg, net);
    return NULL;
}

TEST(boot) {
    fresh();
    wg_boot();
    CHECK(!wg_is_on() && !logs);                // nothing saved, nothing said
    CHECK(owner_gone != NULL);
    save_conf();
    wg_boot();
    CHECK(!wg_is_on());
    conf.on = true;
    save_conf();
    // The tunnel's DNS servers are there from the start, for a saved default route.
    route_table_t t = {0};
    route_t r;
    CHECK(!route_parse(&r, "default wg") && route_put(&t, &r));
    route_out_use(&t);
    conf.dns_count = 1;
    memcpy(conf.dns[0], "\x0a\x40\x00\x01", 4);
    CHECK(!settings_network_change(put_conf, &conf));
    dns_servers_tunnel(NULL);
    wg_boot();
    CHECK_EQ(lwip_ntohl(ip_2_ip4(dns_getserver(0))->addr), 0x0a400001);
    route_out_use(&(route_table_t){0});
    dns_servers_use();
    CHECK(wg_is_on());
    wg_off();
    CHECK(!wg_is_on() && !forgets);
    wg_boot();
    owner_gone();
    CHECK(!wg_is_on());
    CHECK_EQ(forgets, 1);                       // also the last handshake's time
    radio = false;
    wg_boot();
    CHECK(!wg_is_on() && logs);
}

TEST(starts_when_all_is_there) {
    fresh();
    CHECK(strstr(wg_on(), "isn't set up"));
    save_conf();
    network = false;
    CHECK(!wg_on());
    CHECK(claimed && !up);                      // its addresses, before anything else is there
    places = 0;
    poll();
    CHECK_EQ(places, 1);                        // and a new network is looked at
    CHECK_EQ(lookups, 0);
    CHECK(strstr(waiting(), "Wi-Fi"));
    network = true;
    poll();
    poll();
    CHECK_EQ(lookups, 1);                       // one question, however often it's polled
    CHECK(strstr(waiting(), "peer's address"));
    CHECK_EQ(ups, 0);
    dns_answer(true);
    poll();
    CHECK(up && !waiting()[0]);
    CHECK_EQ(due, fake_now + 250000);
    CHECK_MEM(given.priv, conf.priv, 32);
    CHECK_MEM(given.peer_pub, conf.peer_pub, 32);
    CHECK(!given.have_psk);
    CHECK_EQ(given.port, 51821);
    CHECK_EQ(given.keepalive_s, 25);
    CHECK_EQ(lwip_ntohl(given.endpoint.addr), 0xcb007107);
    CHECK_EQ(lwip_ntohl(given.addr.addr), 0x0a630002);
    poll_says = 0;
    poll();
    CHECK_EQ(due, 0);
    poll_says = 250;
    uint64_t s = 0;
    uint32_t ns = 0;
    CHECK(given_hooks.clock(&s, &ns) && s > 1700000000 && ns < 1000000000);
    clock_checked = false;
    CHECK(!given_hooks.clock(&s, &ns));
}

TEST(tries_again) {
    fresh();
    save_conf();
    CHECK(!wg_on());
    poll();
    dns_answer(false);
    poll();
    CHECK(strstr(waiting(), "wasn't found"));
    CHECK_EQ(due, fake_now + 30000000);
    poll();
    CHECK_EQ(lookups, 1);
    fake_now += 30000000;
    dns_says = ERR_OK;
    up_err = "not enough free memory";
    logs = 0;
    poll();
    CHECK_EQ(lookups, 2);
    CHECK(!strcmp(waiting(), "not enough free memory"));
    for (int i = 0; i < 3; i++) {
        fake_now += 30000000;
        poll();
    }
    CHECK_EQ(logs, 1);                          // said once
    CHECK_EQ(lookups, 5);                       // the address may be what is wrong
    CHECK_EQ(ups, 4);
    CHECK(claimed);
    up_err = NULL;
    fake_now += 30000000;
    poll();
    CHECK(up);
}

TEST(an_old_answer_is_dropped) {
    fresh();
    save_conf();
    CHECK(!wg_on());
    poll();
    dns_found_callback old = dns_fn;
    void *old_arg = dns_arg;
    wg_off();
    old("vpn.example.org", &dns_addr, old_arg);
    CHECK(!wg_on());
    poll();
    CHECK_EQ(lookups, 2);
    old("vpn.example.org", &dns_addr, old_arg);
    poll();
    CHECK_EQ(ups, 0);
    dns_answer(true);
    poll();
    CHECK_EQ(ups, 1);
}

TEST(the_peer_moves) {
    running();
    CHECK_EQ(lookups, 1);
    if_stats.state = WG_IF_TRYING;
    if_stats.tries = 5;
    fake_now += 200000000;
    poll();
    CHECK_EQ(lookups, 1);                       // not lost yet
    if_stats.tries = 6;
    dns_says = ERR_INPROGRESS;
    poll();
    CHECK_EQ(lookups, 2);
    dns_answer(true);
    poll();
    CHECK(ip4_addr_isany(&moved));              // still the same
    poll();
    CHECK_EQ(lookups, 2);                       // and not asked all the time
    fake_now += 120000000;
    poll();
    CHECK_EQ(lookups, 3);
    IP_ADDR4(&dns_addr, 203, 0, 113, 8);
    dns_answer(true);
    poll();
    CHECK_EQ(lwip_ntohl(moved.addr), 0xcb007108);
    if_stats.state = WG_IF_UP;
    fake_now += 120000000;
    poll();
    CHECK_EQ(lookups, 3);
}

static err_t none_out(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    (void)n;
    (void)p;
    (void)to;
    return ERR_OK;
}
static err_t tunnel_netif(struct netif *n) {
    n->name[0] = 'w';
    n->name[1] = 'g';
    n->output = none_out;
    return ERR_OK;
}

// By the routes, not by the subnet alone.
TEST(covers) {
    static struct netif tunnel;
    ip4_addr_t a, m, none = {0};
    IP4_ADDR(&a, 10, 99, 0, 2);
    IP4_ADDR(&m, 255, 255, 255, 0);
    netif_add(&tunnel, &a, &m, &none, NULL, tunnel_netif, ip4_input);
    netif_set_up(&tunnel);
    netif_set_link_up(&tunnel);
    ip_addr_t in, outside;
    IP_ADDR4(&in, 10, 99, 0, 77);
    IP_ADDR4(&outside, 10, 99, 1, 77);
    fresh();
    CHECK(!wg_covers(&in));
    running();
    CHECK(wg_covers(&in));
    CHECK(!wg_covers(&outside));
    route_table_t t = {0};
    route_t r;
    CHECK(!route_parse(&r, "default wg") && route_put(&t, &r));
    route_out_use(&t);
    CHECK(wg_covers(&outside));
    // The tunnel's own DNS servers, while it has the default route.
    conf.dns_count = 1;
    memcpy(conf.dns[0], "\x0a\x40\x00\x01", 4);
    save_conf();
    CHECK_EQ(lwip_ntohl(ip_2_ip4(dns_getserver(0))->addr), 0x0a400001);
    owner_gone();
    CHECK(ip_addr_isany(dns_getserver(0)));
    route_out_use(&(route_table_t){0});
    CHECK(!up && !wg_covers(&in));
    netif_remove(&tunnel);
}

TEST_MAIN(RUN(load_and_save);  RUN(boot);
          RUN(starts_when_all_is_there); RUN(tries_again); RUN(an_old_answer_is_dropped);
          RUN(the_peer_moves); RUN(covers); wg_off();)
