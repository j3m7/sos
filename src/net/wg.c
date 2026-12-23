// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg.h"

#include <string.h>
#include <sys/time.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "core/board.h"
#include "core/featstore.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "net/resolve.h"
#include "net/wifi.h"
#include "time/timesync.h"

#define RETRY_US    30000000u               // after a lookup or a start that failed
// A peer whose address changed doesn't answer at the old one: look its name up again after this
// many handshakes without an answer (one goes out every 5 s), and this long after the last time.
#define LOST_TRIES  6u
#define LOOKUP_US   120000000u

static bool on, running;                    // running: the interface is up
static const char *waiting;
static char host[WG_CONF_HOST_MAX + 1];
static bool literal;                        // host is an address
static uint8_t net_addr[4], net_prefix;
static ip4_addr_t endpoint;
static uint64_t retry_at, looked_up_at;

// The lookup. lwIP's callback fills it, in an interrupt.
static struct {
    uint32_t id;                            // an answer to an older question is dropped
    bool asked, done;
    ip4_addr_t addr;                        // any: the lookup failed
} lookup;

static void found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    if ((uint32_t)(uintptr_t)arg != lookup.id || !lookup.asked)
        return;
    ip4_addr_set_any(&lookup.addr);
    if (addr)
        ip4_addr_copy(lookup.addr, *ip_2_ip4(addr));
    lookup.done = true;
    loop_wake(WAKE_NET);
}

static void look_up(uint64_t now) {
    ip_addr_t addr;
    looked_up_at = now;
    cyw43_arch_lwip_begin();
    lookup.id++;
    lookup.asked = true;
    lookup.done = false;
    err_t e = net_resolve(host, &addr, found, (void *)(uintptr_t)lookup.id);
    if (e == ERR_OK)
        found(host, &addr, (void *)(uintptr_t)lookup.id);
    else if (e != ERR_INPROGRESS)
        found(host, NULL, (void *)(uintptr_t)lookup.id);
    cyw43_arch_lwip_end();
}

// The lookup's answer, once: true with it in *a (any: it failed).
static bool answer(ip4_addr_t *a) {
    cyw43_arch_lwip_begin();
    bool got = lookup.asked && lookup.done;
    if (got) {
        *a = lookup.addr;
        lookup.asked = false;
    }
    cyw43_arch_lwip_end();
    return got;
}

// --- the settings --------------------------------------------------------------------------------

const char *wg_load(wg_conf_t *c) {
    size_t len;
    memset(c, 0, sizeof(*c));
    uint8_t *list = heap_alloc_reserved(HEAP_NET, FEATREC_MAX);
    if (!list)
        return "not enough free memory";
    featrec_status_t st = featstore_load(list, FEATREC_MAX, &len);
    if (st == FEATREC_OK)
        wg_conf_get(list, len, c);
    keyprov_wipe(list, FEATREC_MAX);
    heap_release(HEAP_NET, list);
    if (st == FEATREC_UNOPENED)
        return featstore_unavailable() ? featstore_unavailable()
                                       : "the saved settings don't open: set the tunnel up again";
    if (st == FEATREC_NEWER || st == FEATREC_TOO_LONG)
        return "the saved settings are from newer firmware";
    return NULL;
}

const char *wg_save(const wg_conf_t *c) {
    size_t len;
    uint8_t *list = heap_alloc_reserved(HEAP_NET, FEATREC_MAX);
    if (!list)
        return "not enough free memory";
    // Another feature's fields stay. A record that doesn't open is another owner's: replaced.
    featrec_status_t st = featstore_load(list, FEATREC_MAX, &len);
    const char *err = NULL;
    if (st == FEATREC_NEWER || st == FEATREC_TOO_LONG)
        err = "the saved settings are from newer firmware";
    else if (!wg_conf_put(list, &len, FEATREC_MAX, c))
        err = "the feature settings are full";
    else
        err = featstore_save(list, len);
    keyprov_wipe(list, FEATREC_MAX);
    heap_release(HEAP_NET, list);
    return err;
}

void wg_forget(wg_conf_t *c) {
    keyprov_wipe(c, sizeof(*c));
}

// --- on and off ----------------------------------------------------------------------------------

static bool clock_now(uint64_t *s, uint32_t *ns) {
    struct timeval t;
    if (!timesync_clock_checked() || gettimeofday(&t, NULL))
        return false;
    *s = (uint64_t)t.tv_sec;
    *ns = (uint32_t)t.tv_usec * 1000;
    return true;
}

static void wake(void) {
    loop_wake(WAKE_NET);
}

static void stop(void) {
    wg_if_down();
    running = false;
    cyw43_arch_lwip_begin();
    lookup.asked = false;
    cyw43_arch_lwip_end();
}

static const char *turn_on(const wg_conf_t *c) {
    ip4_addr_t a;
    if (!board_radio_ok())
        return "the Wi-Fi chip isn't working";
    if (!wg_conf_complete(c))
        return "it isn't set up ('wg setup')";
    if (on)
        stop();
    memcpy(host, c->host, sizeof(host));
    literal = ip4addr_aton(host, &a) != 0;
    memcpy(net_addr, c->addr, 4);
    net_prefix = c->prefix;
    ip4_addr_set_any(&endpoint);
    retry_at = 0;
    waiting = "for the Wi-Fi network";
    on = true;
    loop_due_now();
    return NULL;
}

const char *wg_on(void) {
    wg_conf_t c;
    const char *err = wg_load(&c);
    if (!err)
        err = turn_on(&c);
    wg_forget(&c);
    return err;
}

void wg_off(void) {
    if (on)
        stop();
    on = false;
    waiting = NULL;
}

bool wg_is_on(void) {
    return on;
}

void wg_boot(void) {
    wg_conf_t c;
    settings_on_owner_gone(wg_off);         // `config reset`: the keys were the old owner's
    const char *err = wg_load(&c);
    if (!err && c.on)
        err = turn_on(&c);
    if (err)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wg: not started: %s", err);
    wg_forget(&c);
}

// --- the main loop -------------------------------------------------------------------------------

// The interface, with the keys read from flash for it.
static const char *start(uint64_t now) {
    static const wg_if_hooks_t hooks = {random_bytes, NULL, clock_now, wake};
    wg_conf_t c;
    wg_if_config_t i = {0};
    const char *err = wg_load(&c);
    if (!err && !wg_conf_complete(&c))
        err = "it isn't set up ('wg setup')";
    if (!err) {
        memcpy(i.priv, c.priv, sizeof(i.priv));
        memcpy(i.peer_pub, c.peer_pub, sizeof(i.peer_pub));
        memcpy(i.psk, c.psk, sizeof(i.psk));
        i.have_psk = c.have_psk;
        i.endpoint = endpoint;
        i.port = c.port;
        IP4_ADDR(&i.addr, c.addr[0], c.addr[1], c.addr[2], c.addr[3]);
        i.prefix = c.prefix;
        i.keepalive_s = c.keepalive_s;
        err = wg_if_up(&i, &hooks, &cyw43_state.netif[CYW43_ITF_STA], now / 1000);
    }
    wg_forget(&c);
    keyprov_wipe(&i, sizeof(i));
    return err;
}

static void not_yet(const char *why, uint64_t now) {
    if (waiting != why)                     // said once, not at every try
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wg: waiting: %s", why);
    waiting = why;
    retry_at = now + RETRY_US;
    loop_due(retry_at);
}

// Bring the interface up: the network, the peer's address, then the memory.
static void begin(uint64_t now) {
    if (!wifi_up()) {
        waiting = "for the Wi-Fi network";
        return;                             // its coming up wakes the loop
    }
    if (now < retry_at) {
        loop_due(retry_at);
        return;
    }
    if (ip4_addr_isany(&endpoint)) {
        ip4_addr_t a;
        if (!lookup.asked)
            look_up(now);
        if (!answer(&a)) {
            if (!retry_at)
                waiting = "for the peer's address";
            return;
        }
        if (ip4_addr_isany(&a)) {
            not_yet("the peer's name wasn't found; trying again", now);
            return;
        }
        endpoint = a;
    }
    const char *err = start(now);
    if (err) {
        not_yet(err, now);
        return;
    }
    running = true;
    waiting = NULL;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wg: on, peer %s", ip4addr_ntoa(&endpoint));
}

// The peer doesn't answer: has its name another address by now?
static void follow_peer(uint64_t now) {
    ip4_addr_t a;
    wg_if_stats_t s;
    if (literal)
        return;
    if (answer(&a)) {
        if (!ip4_addr_isany(&a) && !ip4_addr_eq(&a, &endpoint)) {
            endpoint = a;
            wg_if_set_endpoint(&endpoint);
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wg: the peer moved to %s",
                    ip4addr_ntoa(&endpoint));
        }
        return;
    }
    if (lookup.asked || now - looked_up_at < LOOKUP_US || !wifi_up())
        return;
    wg_if_stats(&s, now / 1000);
    if (s.state != WG_IF_UP && s.tries >= LOST_TRIES)
        look_up(now);
}

void wg_poll(void) {
    if (!on)
        return;
    uint64_t now = time_us_64();
    if (!running) {
        begin(now);
        if (!running)
            return;
    }
    follow_peer(now);
    uint32_t ms = wg_if_poll(now / 1000);
    if (ms == 0)
        loop_due_now();
    else
        loop_due(now + ms * 1000ull);
}

void wg_status(wg_status_t *s) {
    memset(s, 0, sizeof(*s));
    s->on = on;
    s->waiting = waiting;
    s->endpoint = endpoint;
    s->now_ms = time_us_64() / 1000;
    if (running)
        wg_if_stats(&s->t, s->now_ms);
}

bool wg_covers(const ip_addr_t *to) {
    if (!running || !IP_IS_V4(to))
        return false;
    ip4_addr_t ours, mask;
    IP4_ADDR(&ours, net_addr[0], net_addr[1], net_addr[2], net_addr[3]);
    ip4_addr_set_u32(&mask, lwip_htonl(0xffffffffu << (32 - net_prefix)));
    return ip4_addr_net_eq(ip_2_ip4(to), &ours, &mask);
}
