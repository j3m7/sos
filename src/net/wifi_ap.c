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
#include "net/ap_conf.h"
#include "net/ap_dhcp.h"
#include "net/ap_dns.h"
#include "net/dns_servers.h"
#include "net/prefix.h"
#include "net/wifi.h"
#include "net/wifi_psk.h"

#define PSK_SLICE       32u                 // HMACs a pass: about 1 ms on a Pico 2 W (net/wifi.c)
#define SETTLE_MS       300u                // between taking a network down and starting the next
#define RETRY_MS        10000u
#define SAID_MS         60000u
#define CLIENTS         10                  // the chip's maxassoc, before it was asked (§3.1 there)
#define LIST_MS         30000u              // between two looks at who is there
#define LIST_SOON_MS    1000u               // when a message waits for it
#define LOOK_US         1000000u            // while up: is it still?
#define SET_KEY         (268u << 1 | 1u)    // WLC_SET_WSEC_PMK
// WLC_SCB_DEAUTHENTICATE_FOR_REASON (201), as cyw43_ioctl() takes a number to set. The reasons are the
// standard's (IEEE 802.11, table 9-49).
#define SEND_AWAY       (201u << 1 | 1u)
#define GET_CLIENTS     (159u << 1)         // WLC_GET_ASSOCLIST, a number to get
#define REASON_INVALID  2u                  // the authentication from before holds no longer
#define REASSOC_IND     10u                 // the chip's event: a client has associated again

typedef enum { A_OFF, A_KEY, A_UP, A_WAIT } ap_st_t;

static ap_st_t state;
static absolute_time_t next;                // A_OFF, A_WAIT: not before
static const char *why = "off", *logged;     // logged: the reason last said why it didn't start
static wifi_psk_job_t *job;                 // A_KEY: heap, it holds secrets
static char name[AP_NAME_MAX + 1];          // of the network that is starting or up
static int max_clients;
static unsigned on_channel, security;
static char passphrase[sizeof(((settings_network_t *)0)->ap_password)];    // A_KEY only: for WPA3
static char wpa2_key[WIFI_PSK_HEX_LEN + 1];    // start() only
static bool key_failed;
static char chip_has[sizeof(passphrase)];   // the WPA3 password the chip was given since it started
static uint8_t on_prefix;
static bool serving, naming;                // the DHCP and the DNS server have their sockets
static absolute_time_t list_at, list_soon;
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
    serving = ap_dhcp_open(n, max_clients > 0 ? (unsigned)max_clients : CLIENTS, hostname);
    naming = ap_dns_open(n);
}

// Before the driver removes it.
void sos_cyw43_ap_removed(void) {
    ap_dns_close();
    ap_dhcp_close();
}

bool wifi_ap_needs_restart(void) {
    const settings_network_t *net = settings_network();
    return ap_conf_security(net) != AP_WPA2 && chip_has[0] && strcmp(chip_has, net->ap_password);
}

static void drop_job(void) {
    wifi_psk_wipe(passphrase, sizeof(passphrase));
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

// WPA3 takes the passphrase, WPA2 the key worked out from it (begin()), and the driver has one field for
// both. The chip keeps the first WPA3 password it is given until it is reset, but takes a new WPA2 key each
// time (docs/design/access-point.md §3.3). So with both on offer the driver is given the passphrase, and
// the WPA2 key is put right here: the driver has set the network up, and it isn't on the air yet. Only a
// request without an answer is noticed, as the driver doesn't pass on a chip's no: then WPA2 clients
// would be refused.
int __real_cyw43_ll_wifi_ap_init(cyw43_ll_t *ll, size_t ssid_len, const uint8_t *ssid, uint32_t auth,
                                 size_t key_len, const uint8_t *key, uint32_t channel);
int __wrap_cyw43_ll_wifi_ap_init(cyw43_ll_t *ll, size_t ssid_len, const uint8_t *ssid, uint32_t auth,
                                 size_t key_len, const uint8_t *key, uint32_t channel);
int __wrap_cyw43_ll_wifi_ap_init(cyw43_ll_t *ll, size_t ssid_len, const uint8_t *ssid, uint32_t auth,
                                 size_t key_len, const uint8_t *key, uint32_t channel) {
    int err = __real_cyw43_ll_wifi_ap_init(ll, ssid_len, ssid, auth, key_len, key, channel);
    if (err || auth != CYW43_AUTH_WPA3_WPA2_AES_PSK)
        return err;
    uint8_t buf[4 + WIFI_PSK_HEX_LEN] = {WIFI_PSK_HEX_LEN, 0, 1};      // wsec_pmk_t, as the driver fills it
    memcpy(buf + 4, wpa2_key, WIFI_PSK_HEX_LEN);
    cyw43_delay_ms(2);                      // as the driver does before it sets a key
    key_failed = cyw43_ll_ioctl(ll, SET_KEY, sizeof(buf), buf, CYW43_ITF_AP) != 0;
    wifi_psk_wipe(buf, sizeof(buf));
    return 0;
}

static void send_away(const uint8_t mac[6], uint32_t reason) {
    uint8_t buf[12] = {0};                  // scb_val_t
    memcpy(buf, &reason, 4);
    memcpy(buf + 4, mac, 6);
    cyw43_ioctl(&cyw43_state, SEND_AWAY, sizeof(buf), buf, CYW43_ITF_AP);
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
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: a client from before "
                    "(%02x:%02x:%02x:%02x:%02x:%02x) has to start over", macs[i][0], macs[i][1],
                    macs[i][2], macs[i][3], macs[i][4], macs[i][5]);
            next_said = make_timeout_time_ms(SAID_MS);
        }
    }
}

// False: the chip didn't answer. (The driver's cyw43_wifi_ap_get_stas() calls that no clients.)
static bool read_clients(int *n, uint8_t (*macs)[6]) {
    uint8_t buf[4 + WIFI_AP_CLIENTS_MAX * 6] = {0};     // maclist_t: how many, and they
    uint32_t count = max_clients > 0 && max_clients < (int)WIFI_AP_CLIENTS_MAX
        ? (uint32_t)max_clients : WIFI_AP_CLIENTS_MAX;
    memcpy(buf, &count, 4);
    if (cyw43_ioctl(&cyw43_state, GET_CLIENTS, 4 + count * 6, buf, CYW43_ITF_AP))
        return false;
    uint32_t got;
    memcpy(&got, buf, 4);
    if (got > count)
        got = count;
    memcpy(macs, buf + 4, got * 6);
    *n = (int)got;
    return true;
}

// Who is there, for the DHCP server: read here, as it takes a request to the chip.
static void poll_clients(void) {
    cyw43_arch_lwip_begin();
    if (strcmp(hostname, settings()->hostname)) {       // `hostname`: or a client could take the new one
        snprintf(hostname, sizeof(hostname), "%s", settings()->hostname);
        ap_dhcp_rename(hostname);
    }
    bool waits = ap_dhcp_waits();
    cyw43_arch_lwip_end();
    if (time_reached(waits ? list_soon : list_at)) {
        uint8_t macs[WIFI_AP_CLIENTS_MAX][6];
        int n = WIFI_AP_CLIENTS_MAX;
        bool read = read_clients(&n, macs);
        list_at = make_timeout_time_ms(LIST_MS);
        list_soon = make_timeout_time_ms(LIST_SOON_MS);
        if (read) {                         // else nobody's lease ends, and what waits goes on waiting
            cyw43_arch_lwip_begin();
            ap_dhcp_clients((const uint8_t (*)[6])macs, (unsigned)n);
            cyw43_arch_lwip_end();
        }
    } else if (waits) {
        loop_due(to_us_since_boot(list_soon));
    }
    ap_dhcp_news_t x;
    for (;;) {
        cyw43_arch_lwip_begin();
        bool some = ap_dhcp_news(&x);
        cyw43_arch_lwip_end();
        if (!some)
            break;
        const uint8_t *m = x.lease.mac;
        char ip[PREFIX_TEXT];
        prefix_text(x.lease.address, 32, ip);
        if (x.what == DHCPD_NEW)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: %02x:%02x:%02x:%02x:%02x:%02x (%s) has %s",
                    m[0], m[1], m[2], m[3], m[4], m[5], x.lease.name[0] ? x.lease.name : "no name", ip);
        else if (x.what == DHCPD_IN_USE)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: a client says %s is in use", ip);
        else if (x.what == DHCPD_FULL)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: no address left for a client");
        else
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: %u more messages about addresses left out",
                    x.missed);
    }
}

static void take_down(void) {
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, false, cyw43_arch_get_country_code());
}

bool wifi_ap_stop(void) {
    bool was = state == A_UP;
    drop_job();
    if (was) {
        // The clients aren't told: one that knows goes to its next saved network, and isn't there when
        // this one is back after a restart (docs/design/access-point.md §3.2).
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
    security = ap_conf_security(net);
    if (!ap_conf_security_name(security)) {
        later("its security isn't known to this firmware: 'wifi ap set security'");
        return;
    }
    address.addr = lwip_htonl(a);
    mask.addr = lwip_htonl(prefix_mask(prefix));
    snprintf(hostname, sizeof(hostname), "%s", settings()->hostname);
    ap_conf_name(net, hostname, name);
    if (wifi_ap_needs_restart()) {          // it would let in who has the old one, nobody with the new
        later("the Wi-Fi chip takes a new passphrase for WPA3 only after a restart: 'reboot'");
        return;
    }
    snprintf(passphrase, sizeof(passphrase), "%s", net->ap_password);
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
    if (security != AP_WPA2) {
        memcpy(chip_has, passphrase, sizeof(chip_has));
        memcpy(wpa2_key, hex, sizeof(wpa2_key));
        cyw43_wifi_ap_set_password(&cyw43_state, strlen(passphrase), (const uint8_t *)passphrase);
    } else {
        cyw43_wifi_ap_set_password(&cyw43_state, WIFI_PSK_HEX_LEN, (const uint8_t *)hex);
    }
    cyw43_wifi_ap_set_auth(&cyw43_state, security == AP_WPA3 ? CYW43_AUTH_WPA3_SAE_AES_PSK
                           : security == AP_WPA3_WPA2 ? CYW43_AUTH_WPA3_WPA2_AES_PSK
                           : CYW43_AUTH_WPA2_AES_PSK);
    key_failed = false;
    cyw43_wifi_ap_set_channel(&cyw43_state, channel);
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, true, cyw43_arch_get_country_code());
    memset(hex, '0', WIFI_PSK_HEX_LEN);     // the driver's copy: the chip has it now
    cyw43_wifi_ap_set_password(&cyw43_state, WIFI_PSK_HEX_LEN, (const uint8_t *)hex);
    wifi_psk_wipe(hex, sizeof(hex));
    wifi_psk_wipe(wpa2_key, sizeof(wpa2_key));
    drop_job();
    if (key_failed) {
        take_down();
        later("the Wi-Fi chip didn't answer when its WPA2 key was set");
        return;
    }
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
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: '%s' is up with %s on channel %u, address "
            "%s, at most %d clients", name, ap_conf_security_name(security), channel, ip, max_clients);
    if (!serving)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "wifi ap: no DHCP server: no socket or memory for it");
    if (!naming)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "wifi ap: no DNS server: no socket or memory for it");
    list_at = list_soon = get_absolute_time();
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
            poll_clients();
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
                              .name = name, .channel = on_channel, .security = security,
                              .address = lwip_ntohl(address.addr), .prefix = on_prefix,
                              .old_key = old_key};
}

void wifi_ap_key_changed(void) {
    old_key = true;
}

unsigned wifi_ap_clients(uint8_t macs[WIFI_AP_CLIENTS_MAX][6]) {
    int n = WIFI_AP_CLIENTS_MAX;
    return state == A_UP && read_clients(&n, macs) ? (unsigned)n : 0;
}

bool wifi_ap_lease(const uint8_t mac[6], dhcpd_lease_t *out) {
    cyw43_arch_lwip_begin();
    bool has = ap_dhcp_lease(mac, out);
    cyw43_arch_lwip_end();
    return has;
}
