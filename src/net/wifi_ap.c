// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wifi_ap.h"

#include <stdio.h>
#include <string.h>

#include "lwip/netif.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#include "core/board.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "net/ap_conf.h"
#include "net/dns_servers.h"
#include "net/prefix.h"
#include "net/wifi.h"
#include "net/wifi_psk.h"

#define PSK_SLICE       32u                 // HMACs a pass: about 1 ms on a Pico 2 W (net/wifi.c)
#define SETTLE_MS       300u                // between taking a network down and starting the next
#define RETRY_MS        10000u
#define SAID_MS         60000u
#define LOOK_US         1000000u            // while up: is it still?
#define SECURITY        CYW43_AUTH_WPA2_AES_PSK
#define GOODBYE_MS      50u                 // for the notices to go out before the network goes
// WLC_SCB_DEAUTHENTICATE_FOR_REASON (201), as cyw43_ioctl() takes a number to set. The reasons are the
// standard's (IEEE 802.11, table 9-49).
#define SEND_AWAY       (201u << 1 | 1u)
#define REASON_INVALID  2u                  // the authentication from before holds no longer
#define REASON_LEAVING  3u                  // the network goes
#define REASSOC_IND     10u                 // the chip's event: a client has associated again

typedef enum { A_OFF, A_KEY, A_UP, A_WAIT } ap_st_t;

static ap_st_t state;
static absolute_time_t next;                // A_OFF, A_WAIT: not before
static const char *why = "off", *logged;     // logged: the reason last said why it didn't start
static wifi_psk_job_t *job;                 // A_KEY: heap, it holds secrets
static char name[AP_NAME_MAX + 1];          // of the network that is starting or up
static int max_clients;
static unsigned on_channel;
static uint8_t on_prefix;
static bool old_key;                        // up with the passphrase from before `key new`
static uint8_t again[4][6];                 // clients to send away; under the driver's lock
static unsigned again_n;
static absolute_time_t next_said;

// For the driver's hook, which runs inside cyw43_wifi_set_up(). lwIP keeps the hostname's pointer.
static ip4_addr_t address, mask;
static char hostname[sizeof(((sos_config_t *)0)->hostname)];

bool wifi_ap_on(void) {
    return !settings_unread(SETREC_NETWORK) && settings_network()->ap_on;
}

bool wifi_ap_up(void) {
    return state == A_UP;
}

// The driver has just added its interface, with an address and a gateway of its own, and nothing is on
// the air yet (cyw43_cb_tcpip_init()). A gateway would be a way out for everything (net/route.h).
void sos_cyw43_ap_added(struct netif *n) {
    static const ip4_addr_t none;
    netif_set_addr(n, &address, &mask, &none);
    netif_set_hostname(n, hostname);
}

static void drop_job(void) {
    if (job) {
        wifi_psk_abort(job);
        heap_release(HEAP_WIFI, job);
        job = NULL;
    }
}

static void later(const char *reason) {
    if (reason != logged)                   // once, not at every try
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: not started: %s", reason);
    why = logged = reason;
    drop_job();
    state = A_WAIT;
    next = make_timeout_time_ms(RETRY_MS);
}

static bool send_away(const uint8_t mac[6], uint32_t reason) {
    uint8_t buf[12] = {0};                  // scb_val_t
    memcpy(buf, &reason, 4);
    memcpy(buf + 4, mac, 6);
    return cyw43_ioctl(&cyw43_state, SEND_AWAY, sizeof(buf), buf, CYW43_ITF_AP) == 0;
}

// A client that associates again, as one does that was on the network before it stopped, is let in by
// the chip but gets no keys: it starts the exchange only for a new association. So such a client is
// told that it has to start over. Here the driver handles an event: no request to the chip.
void __real_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev);
void __wrap_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev);
void __wrap_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev) {
    __real_cyw43_cb_process_async_event(data, ev);
    if (ev->interface == CYW43_ITF_AP && ev->event_type == REASSOC_IND && ev->status == 0 &&
        again_n < count_of(again))          // one too many tries again by itself
        memcpy(again[again_n++], ev->_1 + 8, 6);    // the event's address
}

static void send_away_again(void) {
    uint8_t macs[count_of(again)][6];
    cyw43_arch_lwip_begin();
    unsigned n = again_n;
    memcpy(macs, again, sizeof(macs));
    again_n = 0;
    cyw43_arch_lwip_end();
    for (unsigned i = 0; i < n; i++) {
        send_away(macs[i], REASON_INVALID);
        // Not each time: one that always comes back in this way does so every few seconds.
        if (time_reached(next_said)) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: a client from before (…%02x:%02x:%02x) has "
                    "to start over", macs[i][3], macs[i][4], macs[i][5]);
            next_said = make_timeout_time_ms(SAID_MS);
        }
    }
}

static void take_down(void) {
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, false, cyw43_arch_get_country_code());
}

bool wifi_ap_stop(void) {
    bool was = state == A_UP;
    drop_job();
    if (was) {
        // Each by itself: of the chip's own notice to all of them nothing is heard.
        uint8_t macs[WIFI_AP_CLIENTS_MAX][6];
        // A chip that doesn't answer takes up to 2 s a request: then no more of them than needed, and
        // the watchdog is fed between, as this comes before a restart too.
        unsigned n = wifi_ap_clients(macs), told = 0;
        wdog_feed();
        while (told < n && send_away(macs[told], REASON_LEAVING))
            told++;
        if (told)
            sleep_ms(GOODBYE_MS);
        wdog_feed();
        take_down();
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: '%s' stopped", name);
    }
    if (state != A_OFF) {
        cyw43_arch_lwip_begin();
        dns_servers_off(false);
        again_n = 0;
        cyw43_arch_lwip_end();
    }
    state = A_OFF;
    why = "off";
    logged = NULL;
    next = make_timeout_time_ms(was ? SETTLE_MS : 0);
    return was;
}

// Worked out here and not left to the chip, which with the passphrase lets nobody in
// (docs/design/access-point.md §3.1).
static void begin(void) {
    const settings_network_t *net = settings_network();
    uint32_t a;
    uint8_t prefix;
    ap_conf_address(net, &a, &prefix);
    on_prefix = prefix;
    if (net->wg_prefix) {
        const uint8_t *w = net->wg_addr;
        uint32_t tunnel = (uint32_t)w[0] << 24 | (uint32_t)w[1] << 16 | (uint32_t)w[2] << 8 | w[3];
        if (ap_conf_overlaps(a, prefix, tunnel, net->wg_prefix)) {
            later("the tunnel has these addresses: 'wifi ap set address'");
            return;
        }
    }
    if (ap_conf_security(net) != AP_WPA2) {
        later("its security isn't known to this firmware: 'wifi ap set security'");
        return;
    }
    address.addr = lwip_htonl(a);
    mask.addr = lwip_htonl(prefix_mask(prefix));
    snprintf(hostname, sizeof(hostname), "%s", settings()->hostname);
    ap_conf_name(net, hostname, name);
    job = heap_alloc_in(HEAP_WIFI, HEAP_INTERNAL, sizeof(*job));
    if (!job) {
        later("no memory for its key");
        return;
    }
    if (!wifi_psk_start(job, net->ap_password, name)) {
        later("it has no usable passphrase: 'wifi ap key new'");
        return;
    }
    old_key = false;                        // the job has the saved passphrase
    state = A_KEY;
    why = "starting";
}

// The network's state from the chip: the driver looks at no answer while it starts one.
static bool on_air(void) {
    uint8_t buf[8] = "bss";
    uint32_t v = CYW43_ITF_AP;
    memcpy(buf + 4, &v, 4);
    if (!(cyw43_state.itf_state & (1u << CYW43_ITF_AP)) ||
        cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, sizeof(buf), buf, CYW43_ITF_STA))
        return false;
    memcpy(&v, buf, 4);
    return v == 1;
}

static void start(void) {
    uint8_t key[WIFI_PSK_LEN];
    char hex[WIFI_PSK_HEX_LEN + 1];
    bool ok = wifi_psk_finish(job, key);
    drop_job();
    if (!ok) {
        later("working out its key failed");
        return;
    }
    wifi_psk_hex(key, hex);
    wifi_psk_wipe(key, sizeof(key));
    unsigned channel = ap_conf_channel(settings_network(), settings()->wifi_country);
    if (settings_network()->ap_channel && settings_network()->ap_channel != channel)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: channel %u isn't for this country ('wifi "
                "country'): %u in its place", settings_network()->ap_channel, channel);
    cyw43_wifi_ap_set_ssid(&cyw43_state, strlen(name), (const uint8_t *)name);
    cyw43_wifi_ap_set_password(&cyw43_state, WIFI_PSK_HEX_LEN, (const uint8_t *)hex);
    cyw43_wifi_ap_set_auth(&cyw43_state, SECURITY);
    cyw43_wifi_ap_set_channel(&cyw43_state, channel);
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, true, cyw43_arch_get_country_code());
    memset(hex, '0', WIFI_PSK_HEX_LEN);     // the driver's copy: the chip has it now
    cyw43_wifi_ap_set_password(&cyw43_state, WIFI_PSK_HEX_LEN, (const uint8_t *)hex);
    wifi_psk_wipe(hex, sizeof(hex));
    if (!on_air()) {
        take_down();
        later("the Wi-Fi chip didn't start it (see dmesg)");
        return;
    }
    // After the station was enabled, which gives lwIP a DNS server of the driver's.
    cyw43_arch_lwip_begin();
    dns_servers_off(true);
    cyw43_arch_lwip_end();
    on_channel = channel;
    max_clients = 0;
    cyw43_wifi_ap_get_max_stas(&cyw43_state, &max_clients);
    uint32_t ch[3] = {0};                   // channel_info_t: hardware, target, scan channel
    if (!cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_CHANNEL, sizeof(ch), (uint8_t *)ch, CYW43_ITF_STA) &&
        ch[0] != channel)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: the chip is on channel %u, not %u",
                (unsigned)ch[0], channel);
    char ip[PREFIX_TEXT];
    prefix_text(lwip_ntohl(address.addr), 32, ip);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: '%s' is up on channel %u, address %s, at most "
            "%d clients", name, channel, ip, max_clients);
    state = A_UP;
    why = "running";
    logged = NULL;
    loop_wake(WAKE_NET);                    // what waits for a network
}

void wifi_ap_poll(void) {
    if (!wifi_chip_up() || !wifi_ap_on()) {
        if (state != A_OFF)
            wifi_ap_stop();
        return;
    }
    switch (state) {
    case A_OFF:
    case A_WAIT:
        if (time_reached(next))
            begin();
        break;
    case A_KEY:
        if (wifi_psk_step(job, PSK_SLICE))
            start();
        break;
    case A_UP:
        // The driver takes its interfaces away by itself when it starts the chip again.
        if (!(cyw43_state.itf_state & (1u << CYW43_ITF_AP))) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: the driver took it down");
            wifi_ap_stop();
        } else {
            send_away_again();
        }
        break;
    }
    if (state == A_KEY)
        loop_due_now();
    else if (state == A_UP)
        loop_due(time_us_64() + LOOK_US);
    else
        loop_due(to_us_since_boot(next));
}

void wifi_ap_status(wifi_ap_status_t *out) {
    *out = (wifi_ap_status_t){.up = state == A_UP, .state = why,
                              .max_clients = max_clients > 0 ? (unsigned)max_clients : 0,
                              .name = name, .channel = on_channel,
                              .address = lwip_ntohl(address.addr), .prefix = on_prefix,
                              .old_key = old_key};
}

void wifi_ap_key_changed(void) {
    old_key = true;
}

unsigned wifi_ap_clients(uint8_t macs[WIFI_AP_CLIENTS_MAX][6]) {
    int n = WIFI_AP_CLIENTS_MAX;
    if (state != A_UP)
        return 0;
    cyw43_wifi_ap_get_stas(&cyw43_state, &n, macs[0]);      // 0 if the chip doesn't answer
    return n > 0 ? (unsigned)n : 0;
}
