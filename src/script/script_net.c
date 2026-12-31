// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.wifi.scan, sos.net.resolve and sos.ping on core 0: see script_net.h.

#include "script/script_net.h"
#include "core/board.h"
#include "core/loopwake.h"
#include "net/resolve.h"

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"

#include "script/script_info.h"
#include "net/ping.h"
#include "net/wifi.h"
#include "script/script_bridge.h"
#include "script/script_run.h"

#define SCAN_TIMEOUT_US 5000000         // a scan takes about 0.5 s
#define DNS_TIMEOUT_US  20000000        // as ping's backstop: lwIP's own retries end sooner

typedef struct {
    bool on;                            // a request is being served
    int type;
    uint64_t started_us;
    bool scans;                         // it waits for the Wi-Fi names
    // The lookup's answer, from lwIP's callback (under the lwIP lock). The number tells a late answer to
    // an abandoned lookup from the current one's.
    uint32_t dns_id;
    bool dns_done, dns_ok, dns_refused;
    ip_addr_t dns_addr;
    ping_run_t *run;
} net_t;

static net_t nets[SCRIPT_RUNS];         // one for each script
static uint32_t dns_last;               // the last lookup's number, of all of them
static bool scan_mine;                  // the scan's name collection is a script's to stop

static void dns_cb(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    for (net_t *n = nets; n < nets + SCRIPT_RUNS; n++) {
        if (!n->dns_id || (uint32_t)(uintptr_t)arg != n->dns_id)
            continue;
        if (addr)
            n->dns_addr = *addr;
        n->dns_ok = addr != NULL;
        n->dns_done = true;
        loop_wake(WAKE_NET);
    }
}

static void drop(net_t *n) {
    if (n->run) {
        ping_end(n->run);
        n->run = NULL;
    }
    // Another script may wait for the same names: the last one stops the scan.
    n->scans = false;
    bool more = false;
    for (const net_t *other = nets; other < nets + SCRIPT_RUNS; other++)
        more |= other->scans;
    if (!more) {
        if (scan_mine && wifi_names_active())
            wifi_names_stop();
        scan_mine = false;
    }
    if (board_radio_ok()) {                 // no lwIP without the Wi-Fi chip (#546)
        cyw43_arch_lwip_begin();
        n->dns_id = 0;                      // a late answer is ignored
        cyw43_arch_lwip_end();
    }
    n->on = false;
}

void script_net_drop(unsigned who) {
    drop(&nets[who]);
}

// Start the request; false with *err if it can't.
static bool start(net_t *n, int type, const char *host, uint32_t count, const char **err) {
    n->on = true;
    n->type = type;
    n->started_us = time_us_64();
    switch (type) {
    case LR_SCAN:
        scan_mine |= !wifi_names_active();
        n->scans = true;
        wifi_names_start();
        if (!wifi_names_active()) {
            *err = "Wi-Fi isn't running";
            return false;
        }
        return true;
    case LR_RESOLVE: {
        if (!wifi_network()) {
            *err = "Wi-Fi is not connected";
            return false;
        }
        cyw43_arch_lwip_begin();
        if (!++dns_last)
            ++dns_last;
        n->dns_id = dns_last;
        n->dns_done = n->dns_ok = n->dns_refused = false;
        err_t e = net_resolve(host, &n->dns_addr, dns_cb, (void *)(uintptr_t)n->dns_id);
        if (e == ERR_OK)
            n->dns_done = n->dns_ok = true;     // an address, or a name in lwIP's cache
        else if (e != ERR_INPROGRESS)
            n->dns_done = n->dns_refused = true;
        cyw43_arch_lwip_end();
        return true;
    }
    case LR_PING:
        n->run = ping_begin(host, count, err);
        return n->run != NULL;
    default:
        *err = "unknown request";
        return false;
    }
}

static void add_network(const char *ssid, int rssi, void *arg) {
    script_info_t *w = arg;
    script_info_open(w, "");
    script_info_str(w, "ssid", ssid);
    script_info_int(w, "rssi", rssi);
    script_info_close(w);
}

static void count_network(const char *ssid, int rssi, void *arg) {
    (void)ssid;
    (void)rssi;
    (void)arg;
}

// Is the request finished? Then its answer is in w, or *err is set.
static bool poll(net_t *n, script_info_t *w, const char **err) {
    uint64_t elapsed = time_us_64() - n->started_us;
    switch (n->type) {
    case LR_SCAN:
        if (wifi_names_each(count_network, NULL) && elapsed < SCAN_TIMEOUT_US)
            return false;                       // still scanning
        wifi_names_each(add_network, w);        // strongest first, as Tab lists them
        return true;
    case LR_RESOLVE: {
        bool done, ok;
        ip_addr_t addr;
        cyw43_arch_lwip_begin();
        done = n->dns_done;
        ok = n->dns_ok;
        addr = n->dns_addr;
        cyw43_arch_lwip_end();
        if (!done && elapsed < DNS_TIMEOUT_US)
            return false;
        if (!done || !ok) {
            *err = !done ? "DNS lookup timed out" : n->dns_refused ? net_resolve_refused()
                                                                : "DNS lookup failed";
            return true;
        }
        char ip[IPADDR_STRLEN_MAX];
        ipaddr_ntoa_r(&addr, ip, sizeof(ip));
        script_info_str(w, "address", ip);
        return true;
    }
    case LR_PING: {
        if (ping_advance(n->run))
            return false;
        if (ping_failure(n->run)) {
            *err = ping_failure(n->run);
            return true;
        }
        const ping_stats_t *s = ping_run_stats(n->run);
        char ip[IPADDR_STRLEN_MAX];
        ping_run_address(n->run, ip, sizeof(ip));
        script_info_str(w, "address", ip);
        script_info_int(w, "sent", s->sent);
        script_info_int(w, "received", s->received);
        script_info_int(w, "errors", s->icmp_errors);
        script_info_int(w, "not_sent", s->not_sent);
        if (s->received) {
            script_info_num(w, "min_ms", s->min_us / 1000.0);
            script_info_num(w, "avg_ms", (double)s->sum_us / s->received / 1000.0);
            script_info_num(w, "max_ms", s->max_us / 1000.0);
        }
        return true;
    }
    default:
        *err = "unknown request";
        return true;
    }
}

bool script_net_serve(unsigned who, int type, const char *host, uint32_t count, uint8_t *out, size_t cap,
                   size_t *len, const char **err) {
    *err = NULL;
    *len = 0;
    net_t *n = &nets[who];
    if (!n->on || n->type != type) {
        drop(n);
        if (!start(n, type, host, count, err)) {
            drop(n);
            return true;
        }
    }
    script_info_t w;
    script_info_begin(&w, out, cap);
    if (!poll(n, &w, err))
        return false;
    if (!*err) {
        *len = script_info_end(&w);
        if (!*len && w.failed)
            *err = "the answer didn't fit";
    }
    drop(n);
    return true;
}
