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
#include "net/ap_channel.h"
#include "net/ap_conf.h"
#include "net/ap_dhcp.h"
#include "net/ap_dns.h"
#include "net/ap_refused.h"
#include "net/dns_servers.h"
#include "net/fw_in.h"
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
#define SCAN_MS         8000u               // for the scan that chooses the channel, which takes 0.7 s, after 5 s
                                            // at most for another one to end (net/wifi.c)
#define SCAN_STEP_US    50000u
#define SET_KEY         (268u << 1 | 1u)    // WLC_SET_WSEC_PMK
// WLC_SCB_DEAUTHENTICATE_FOR_REASON (201), as cyw43_ioctl() takes a number to set. The reasons are the
// standard's (IEEE 802.11, table 9-49).
#define SEND_AWAY       (201u << 1 | 1u)
#define GET_CLIENTS     (159u << 1)         // WLC_GET_ASSOCLIST, a number to get
#define REASON_INVALID  2u                  // the authentication from before holds no longer

// A_READY: it has its key, and waits for its turn (net/ap_order.h). A_SCAN: it looks for a channel, and then
// waits for its turn again.
typedef enum { A_OFF, A_KEY, A_READY, A_SCAN, A_UP, A_WAIT } ap_st_t;

static ap_st_t state;
static absolute_time_t next;                // A_OFF, A_WAIT, A_READY: not before
static absolute_time_t since;               // it was to start
static bool chosen, with_station;           // wifi_ap_alone()
static const char *why = "off", *logged;     // logged: the reason last said why it didn't start
static wifi_psk_job_t *job;                 // A_KEY: heap, it holds secrets
static char name[AP_NAME_MAX + 1];          // of the network that is starting or up
static int max_clients;
static unsigned on_channel, security;
static unsigned picked;                     // the channel a scan led to, until it is off; 0: none yet
static unsigned kept;                       // starting again by itself: the channel it was on; else 0
static bool own_pick;                       // up, and started on it
static absolute_time_t scan_until;          // A_SCAN
static bool scans;                          // A_SCAN: the list of wifi_scan_start_for_ap() is ours
static bool scan_lost;                      // ours didn't end in time: the driver takes it for running still
// Secrets, kept while it is up, as its name and security are: when it has to start again by itself it is the
// same network, and what root has set since waits for a start that root asks for (ap-and-station.md §4).
static char passphrase[sizeof(((settings_network_t *)0)->ap_password)];     // for WPA3
static char wpa2_key[WIFI_PSK_HEX_LEN + 1];
static bool key_failed;
static char chip_has[sizeof(passphrase)];   // the WPA3 password the chip was given since it started
static uint8_t on_prefix;
static bool on_set;                         // root chose the address it is up with
static bool dns_off, was_joined;
static bool serving, naming;                // the DHCP and the DNS server have their sockets
static absolute_time_t list_at, list_soon;
static bool old_key;                        // up with the passphrase from before `key new`
static bool forwards;                       // it passes packets on, with what it started with
static uint8_t again[4][6];                 // clients to send away; under the driver's lock
static unsigned again_n;
static ap_refused_t refused;                // under it too
static absolute_time_t next_said, next_said_key;     // each of send_away_again()'s lines has its own

// For the driver's hook, which runs inside cyw43_wifi_set_up(). lwIP keeps the hostname's pointer.
static ip4_addr_t address, mask;
static char hostname[sizeof(((sos_config_t *)0)->hostname)];
static char domain[NET_DOMAIN_MAX + 1];

bool wifi_ap_on(void) {
    return !settings_unread(SETREC_NETWORK) && settings_network()->ap_on;
}

// `wifi ap set join` counts from the next start on, so what it was at this one is kept.
bool wifi_ap_alone(void) {
    bool on = wifi_ap_on();
    if (on && !chosen)
        with_station = settings_network()->ap_join;
    chosen = on;
    return on && !with_station;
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
    serving = ap_dhcp_open(n, max_clients > 0 ? (unsigned)max_clients : CLIENTS, hostname, domain, forwards);
    naming = ap_dns_open(n, forwards);
#if SOS_HAVE_FORWARD
    fw_in_forward(forwards);
#endif
}

// Before the driver removes it.
void sos_cyw43_ap_removed(void) {
#if SOS_HAVE_FORWARD
    fw_in_forward(false);
#endif
    ap_dns_close();
    ap_dhcp_close();
}

bool wifi_ap_needs_restart(void) {
    const settings_network_t *net = settings_network();
    return ap_conf_security(net) != AP_WPA2 && chip_has[0] && strcmp(chip_has, net->ap_password);
}

static void drop_job(void) {
    if (job) {
        wifi_psk_abort(job);
        heap_release(HEAP_WIFI, job);
        job = NULL;
    }
}

static void scan_stop(void) {
    if (scans)
        wifi_scan_stop();
    scans = false;
}

static void forget(void) {
    drop_job();
    scan_stop();
    wifi_psk_wipe(passphrase, sizeof(passphrase));
    wifi_psk_wipe(wpa2_key, sizeof(wpa2_key));
}

static void later(const char *reason) {
    if (reason != logged)                   // once, not at every try
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: not started: %s", reason);
    why = logged = reason;
    forget();                               // the next try is with what is saved then
    kept = 0;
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
void wifi_ap_came_back(const uint8_t mac[6]) {
    ap_refused_again(&refused, mac, to_ms_since_boot(get_absolute_time()));
    if (again_n < count_of(again))          // one too many tries again by itself
        memcpy(again[again_n++], mac, 6);
}

// In the driver's event too.
void wifi_ap_associated(const uint8_t mac[6], uint32_t reason) {
    ap_refused_assoc(&refused, mac, reason, to_ms_since_boot(get_absolute_time()));
}

static void send_away_again(void) {
    uint8_t macs[count_of(again)][6];
    cyw43_arch_lwip_begin();
    unsigned first = again_n;               // from here on: those that were refused
    while (again_n < count_of(again) &&
           ap_refused_due(&refused, again[again_n], to_ms_since_boot(get_absolute_time())))
        again_n++;
    unsigned n = again_n;
    memcpy(macs, again, sizeof(macs));
    again_n = 0;
    cyw43_arch_lwip_end();
    for (unsigned i = 0; i < n; i++) {
        send_away(macs[i], REASON_INVALID);
        // Not each time: one that always comes back in this way does so every few seconds.
        absolute_time_t *said = i >= first ? &next_said_key : &next_said;
        if (!time_reached(*said))
            continue;
        *said = make_timeout_time_ms(SAID_MS);
        if (i >= first)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: a client that came with an old key "
                    "(%02x:%02x:%02x:%02x:%02x:%02x) has to log in once more", macs[i][0], macs[i][1],
                    macs[i][2], macs[i][3], macs[i][4], macs[i][5]);
        else
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: a client from before "
                    "(%02x:%02x:%02x:%02x:%02x:%02x) has to start over", macs[i][0], macs[i][1],
                    macs[i][2], macs[i][3], macs[i][4], macs[i][5]);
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

// The channel the chip is to be on. The one it is on right now is another during a scan. 0: no answer.
static unsigned read_channel(void) {
    uint32_t ch[3] = {0};                   // channel_info_t: hardware, target, scan channel
    if (cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_CHANNEL, sizeof(ch), (uint8_t *)ch, CYW43_ITF_STA))
        return 0;
    return ch[1];
}

static bool allowed_here(unsigned channel) {
    return ap_conf_allowed(channel, settings()->wifi_country);
}

static const char not_here[] = "the joined network's channel isn't for one of its own in this country "
                               "('wifi country')";

// Who is there, for the DHCP server, and on which channel, as the chip follows the joined network: read
// here, as it takes requests to the chip.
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
        unsigned channel = read_channel();
        if (channel)
            on_channel = channel;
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
    cyw43_arch_lwip_begin();
    memset(&refused, 0, sizeof(refused));
    cyw43_arch_lwip_end();
    ap_dhcp_free();
}

static void use_dns(bool off) {
    dns_off = off;
    cyw43_arch_lwip_begin();
    dns_servers_off(off);
    cyw43_arch_lwip_end();
}

// Off the air for now: the same network again at the next turn, with an address that is free then.
static void start_again(void) {
    take_down();
    use_dns(false);
    cyw43_arch_lwip_begin();
    again_n = 0;
    cyw43_arch_lwip_end();
    state = A_READY;
    kept = allowed_here(on_channel) ? on_channel : 0;
    why = "starting again";
    since = get_absolute_time();
    next = make_timeout_time_ms(SETTLE_MS);
}

bool wifi_ap_stop(void) {
    bool was = state == A_UP;
    forget();
    if (was) {
        // The clients aren't told: one that knows goes to its next saved network, and isn't there when
        // this one is back after a restart (docs/design/access-point.md §3.2).
        take_down();
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: '%s' stopped", name);
    }
    if (state != A_OFF) {
        use_dns(false);
        cyw43_arch_lwip_begin();
        again_n = 0;
        cyw43_arch_lwip_end();
    }
    state = A_OFF;
    picked = kept = 0;
    scan_lost = false;
    why = "off";
    logged = NULL;
    next = make_timeout_time_ms(was ? SETTLE_MS : 0);
    return was;
}

static ap_joined_t joined_network(void) {
    ap_joined_t j = {0};
    if (!wifi_subnet(&j.address, &j.prefix))
        return (ap_joined_t){0};
    ip4_addr_t dns[DNS_MAX_SERVERS];
    _Static_assert(DNS_MAX_SERVERS <= AP_DNS_MAX, "all of them");
    cyw43_arch_lwip_begin();
    unsigned n = dns_servers_wifi(dns);
    cyw43_arch_lwip_end();
    for (unsigned i = 0; i < n; i++)
        j.dns[i] = lwip_ntohl(dns[i].addr);
    return j;
}

const char *wifi_ap_place(uint32_t *a, uint8_t *prefix) {
    ap_joined_t j = joined_network();
    return ap_conf_place(settings_network(), &j, a, prefix);
}

// Worked out here and not left to the chip, which with the passphrase lets nobody in
// (docs/design/access-point.md §3.1).
static void begin(void) {
    const settings_network_t *net = settings_network();
    uint32_t a;
    uint8_t prefix;
    const char *taken = wifi_ap_place(&a, &prefix);
    if (taken) {                            // before the work on the key; start() looks again
        later(taken);
        return;
    }
    security = ap_conf_security(net);
    if (!ap_conf_security_name(security)) {
        later("its security isn't known to this firmware: 'wifi ap set security'");
        return;
    }
    if (wifi_up() && !allowed_here(read_channel())) {
        later(not_here);
        return;
    }
    ap_conf_name(net, settings()->hostname, name);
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

static void key_done(void) {
    uint8_t key[WIFI_PSK_LEN];
    bool ok = wifi_psk_finish(job, key);
    drop_job();
    if (!ok) {
        later("working out its key failed");
        return;
    }
    wifi_psk_hex(key, wpa2_key);
    wifi_psk_wipe(key, sizeof(key));
    state = A_READY;
    loop_due_now();
}

static void scan_begin(void) {
    state = A_SCAN;
    why = "looking for a channel";
    scan_until = make_timeout_time_ms(SCAN_MS);
}

// Nothing is on the air yet, so no client loses anything by it. Whatever goes wrong, the network starts.
static void scan_step(void) {
    if (!scans)
        scans = !wifi_scan_start_for_ap();  // not while somebody's `wifi scan` has the list: the next pass
    wifi_scan_t s = scans ? wifi_scan_step() : WIFI_SCAN_RUNNING;
    if (s == WIFI_SCAN_RUNNING && !time_reached(scan_until))
        return;
    if (s == WIFI_SCAN_DONE) {
        unsigned n;
        bool full;
        const wifi_station_t *heard = wifi_scan_results(&n, &full);
        picked = ap_channel_pick(heard, n);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi ap: channel %u chosen, %u access points heard", picked, n);
    } else {
        picked = AP_CHANNEL_DEFAULT;
        scan_lost = scans;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: no scan to choose a channel by: %u", picked);
    }
    scan_stop();
    state = A_READY;
    loop_due_now();
}

// Is the channel the board's to choose?
static bool chooses(void) {
    return !ap_conf_channel(settings_network(), settings()->wifi_country);
}

// joined: on the channel of the network the station is on, which the chip keeps to. Else `kept` or, if the
// board chooses, `picked` is set.
static void start(bool joined) {
    char hex[WIFI_PSK_HEX_LEN + 1];
    uint32_t a;
    uint8_t prefix;
    const char *taken = wifi_ap_place(&a, &prefix);
    if (taken) {
        later(taken);
        return;
    }
    address.addr = lwip_htonl(a);
    mask.addr = lwip_htonl(prefix_mask(prefix));
    on_prefix = prefix;
    on_set = ap_conf_address(settings_network(), &a, &prefix);
    snprintf(hostname, sizeof(hostname), "%s", settings()->hostname);
    snprintf(domain, sizeof(domain), "%s", ap_conf_domain(settings_network()));
    forwards = SOS_HAVE_FORWARD && ap_conf_forward(settings_network()) && !wifi_ap_alone();
    bool automatic = !joined && (kept ? own_pick : chooses());
    unsigned channel = joined ? read_channel() : kept ? kept : automatic ? picked
                     : ap_conf_channel(settings_network(), settings()->wifi_country);
    if (!channel) {
        later("the Wi-Fi chip didn't tell the joined network's channel");
        return;
    }
    if (!allowed_here(channel)) {
        later(not_here);
        return;
    }
    if (!ap_dhcp_alloc()) {
        later("no memory for its DHCP server");
        return;
    }
    memcpy(hex, wpa2_key, sizeof(hex));
    if (!joined && !kept && settings_network()->ap_channel && settings_network()->ap_channel != channel)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: channel %u isn't for this country ('wifi "
                "country'): %u in its place", settings_network()->ap_channel, channel);
    cyw43_wifi_ap_set_ssid(&cyw43_state, strlen(name), (const uint8_t *)name);
    if (security != AP_WPA2) {
        memcpy(chip_has, passphrase, sizeof(chip_has));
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
    use_dns(!wifi_joined());
    was_joined = joined;
    on_channel = channel;
    own_pick = automatic;
    kept = 0;
    scan_lost = false;
    max_clients = 0;
    cyw43_wifi_ap_get_max_stas(&cyw43_state, &max_clients);
    unsigned is = read_channel();
    if (is && is != channel) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: the chip is on channel %u, not %u", is, channel);
        on_channel = is;
    }
    char ip[PREFIX_TEXT];
    prefix_text(lwip_ntohl(address.addr), 32, ip);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: '%s' is up with %s on channel %u, address "
            "%s, at most %d clients", name, ap_conf_security_name(security), channel, ip, max_clients);
    if (forwards)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi ap: it passes packets on between its clients and the joined network");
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

// Up: what changes around it.
static void look_around(void) {
    if (dns_off == wifi_joined())
        use_dns(!dns_off);
    bool joined = wifi_up();
    if (joined && !was_joined)
        list_at = get_absolute_time();      // on which channel?
    was_joined = joined;
    poll_clients();
    if (joined && !allowed_here(on_channel)) {
        take_down();
        use_dns(false);
        later(not_here);
        return;
    }
    // Alone, it stays: the tunnel is off then (net/wg_if.c), and root may be connected through this network.
    if (wifi_ap_alone())
        return;
    ap_joined_t j = joined_network();
    const char *clash = ap_conf_clash(settings_network(), &j, lwip_ntohl(address.addr), on_prefix, on_set);
    if (clash) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, on_set ? "wifi ap: stopped: %s"
                : "wifi ap: stopped, to start with a free address: %s", clash);
        start_again();
    }
}

void wifi_ap_poll(void) {
    wifi_ap_alone();                        // off: the choice is made again
    if (!wifi_chip_up() || !wifi_ap_on()) {
        if (state != A_OFF)
            wifi_ap_stop();
        return;
    }
    switch (state) {
    case A_OFF:
    case A_WAIT:
        if (time_reached(next)) {
            since = get_absolute_time();
            begin();
        }
        break;
    case A_KEY:
        if (wifi_psk_step(job, PSK_SLICE))
            key_done();
        break;
    case A_READY:
        if (time_reached(next)) {
            ap_station_t s = wifi_station();
            scan_lost = scan_lost && s.scanning;
            s.scanning = s.scanning && !scan_lost;
            int64_t waited = absolute_time_diff_us(since, get_absolute_time()) / 1000;
            ap_order_t order = ap_order(&s, wifi_ap_alone(), waited < UINT32_MAX ? (uint32_t)waited : UINT32_MAX);
            if (order == AP_ORDER_OWN_CHANNEL && !kept && !picked && chooses())
                scan_begin();
            else if (order != AP_ORDER_WAIT)
                start(order == AP_ORDER_JOINED_CHANNEL);
            else if (!s.joined)
                why = "waiting until the board has joined a network, or looked for one";
        }
        break;
    case A_SCAN:
        scan_step();
        break;
    case A_UP:
        // The driver takes its interfaces away by itself when it starts the chip again.
        if (!(cyw43_state.itf_state & (1u << CYW43_ITF_AP))) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi ap: the driver took it down");
            start_again();
        } else {
            send_away_again();
            look_around();
        }
        break;
    }
    if (state == A_KEY)
        loop_due_now();
    else if (state == A_SCAN)
        loop_due(time_us_64() + SCAN_STEP_US);
    else if (state == A_UP || (state == A_READY && time_reached(next)))     // the station's own times are sooner
        loop_due(time_us_64() + LOOK_US);
    else
        loop_due(to_us_since_boot(next));
}

void wifi_ap_status(wifi_ap_status_t *out) {
    *out = (wifi_ap_status_t){.up = state == A_UP, .state = why, .failed = logged,
                              .dhcp = serving, .dns = naming,
                              .max_clients = max_clients > 0 ? (unsigned)max_clients : 0,
                              .name = name, .domain = domain, .channel = on_channel,
                              .channel_joined = state == A_UP && wifi_up(),
                              .channel_auto = state == A_UP && own_pick && on_channel == picked,
                              .security = security,
                              .address = lwip_ntohl(address.addr), .prefix = on_prefix,
                              .forwards = state == A_UP && forwards, .old_key = old_key};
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
