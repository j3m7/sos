// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg.c: settings from the feature store, the wait for the network and the
// peer's address, a peer that moves. The interface (net/wg_if.h) and the board are stood in for.

#include <stdarg.h>

#include "test.h"

#include "core/board.h"
#include "core/featstore.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "net/resolve.h"
#include "net/wg.h"
#include "net/wifi.h"
#include "pico/cyw43_arch.h"
#include "time/timesync.h"

struct cyw43_stub cyw43_state;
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

// The store: a list in memory.
static uint8_t store[FEATREC_MAX];
static size_t store_len;
static const char *store_err;
static bool store_lost;
const char *featstore_read(featstore_read_fn fn, void *arg, bool *lost) {
    *lost = store_lost;
    if (!store_err)
        fn(store, store_len, arg);
    return store_err;
}
const char *featstore_change(featstore_change_fn fn, void *arg) {
    if (store_err && !store_lost)
        return store_err;
    CHECK(fn(store, &store_len, sizeof(store), arg));
    store_err = NULL;
    store_lost = false;
    return NULL;
}

// Lookups: answered at once, later, or refused.
static err_t dns_says;
static ip_addr_t dns_addr;
static int lookups;
static dns_found_callback dns_fn;
static void *dns_arg;
err_t net_resolve(const char *name, ip_addr_t *addr, dns_found_callback fn, void *arg) {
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
    store_len = 0;
    store_err = up_err = NULL;
    store_lost = false;
    lookups = ups = logs = 0;
    dns_says = ERR_INPROGRESS;
    IP_ADDR4(&dns_addr, 203, 0, 113, 7);
    memset(&if_stats, 0, sizeof(if_stats));
    if_stats.state = WG_IF_IDLE;
    ip4_addr_set_any(&moved);
    conf = (wg_conf_t){.have_priv = true, .have_peer = true, .host = "vpn.example.org",
                       .port = 51821, .addr = {10, 99, 0, 2}, .prefix = 24, .keepalive_s = 25};
    memset(conf.priv, 1, 32);
    memset(conf.peer_pub, 2, 32);
    fake_now += 1000000000;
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
    CHECK(!wg_save(&conf));
    CHECK(!wg_on());
    dns_says = ERR_OK;
    poll();
    CHECK(up);
}

TEST(load_and_save) {
    fresh();
    wg_conf_t c;
    CHECK(!wg_load(&c));
    CHECK(!wg_conf_complete(&c));
    CHECK(!wg_save(&conf));
    CHECK(!wg_load(&c));
    CHECK_MEM(&c, &conf, sizeof(c));
    store_err = "the saved settings don't open";
    store_lost = true;
    CHECK(strstr(wg_load(&c), "don't open") && c.lost);
    CHECK(!wg_save(&conf));                     // another owner's: replaced
    CHECK(!wg_load(&c) && !c.lost);
    store_err = "no memory";
    CHECK(strstr(wg_load(&c), "no memory") && !c.lost && !c.have_priv);
    CHECK(strstr(wg_save(&conf), "no memory"));
}

TEST(other_features_settings_stay) {
    fresh();
    CHECK(featrec_put(store, &store_len, sizeof(store), 900, "x", 1));
    CHECK(!wg_save(&conf));
    size_t n;
    CHECK(featrec_get(store, store_len, 900, &n) && n == 1);
}

TEST(boot) {
    fresh();
    wg_boot();
    CHECK(!wg_is_on() && !logs);                // nothing saved, nothing said
    CHECK(owner_gone != NULL);
    CHECK(!wg_save(&conf));
    wg_boot();
    CHECK(!wg_is_on());
    conf.on = true;
    CHECK(!wg_save(&conf));
    wg_boot();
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
    CHECK(!wg_save(&conf));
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
    CHECK(!wg_save(&conf));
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
    CHECK(!wg_save(&conf));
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

TEST(covers) {
    ip_addr_t in, outside;
    IP_ADDR4(&in, 10, 99, 0, 77);
    IP_ADDR4(&outside, 10, 99, 1, 77);
    fresh();
    CHECK(!wg_covers(&in));
    running();
    CHECK(wg_covers(&in));
    CHECK(!wg_covers(&outside));
    wg_off();
    CHECK(!up && !wg_covers(&in));
}

TEST_MAIN(RUN(load_and_save); RUN(other_features_settings_stay); RUN(boot);
          RUN(starts_when_all_is_there); RUN(tries_again); RUN(an_old_answer_is_dropped);
          RUN(the_peer_moves); RUN(covers); wg_off();)
