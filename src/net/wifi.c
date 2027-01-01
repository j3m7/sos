// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wifi.h"

#include "pico/cyw43_arch.h"
#include <string.h>

#include "pico/stdlib.h"
#include "lwip/dhcp.h"
#include "lwip/prot/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "lwip/stats.h"

#include "core/board.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "net/wifi_names.h"
#include "net/dhcp_again.h"
#include "net/dns_servers.h"
#include "net/wifi_addrask.h"
#include "net/wifi_ap.h"
#include "net/wifi_events.h"
#include "net/wifi_keywait.h"
#include "net/route_out.h"
#include "net/wifi_pick.h"
#include "net/wifi_psk.h"
#include "net/wifi_sec.h"

#define CONNECT_TIMEOUT_MS  30000   // one attempt
#define REJOIN_INTERVAL_MS  3000    // re-issue the join while the network isn't found
// After a failed attempt or a dropped link: wifi_pick_round_delay_ms(), 15 s doubling to 5 min.
// Attempts that are retried after QUICK_RETRY_DELAY_MS instead. Some access points leave
// authentication frames unanswered now and then; when the firmware's own retry times out too,
// the join fails (SET_SSID status 1, CYW43_LINK_FAIL) but an immediate new attempt usually works.
#define QUICK_RETRIES       2
#define QUICK_RETRY_DELAY_MS 1000
// How long CYW43_LINK_BADAUTH must last before it counts as a wrong password. The driver also
// reports it briefly when an authentication frame times out (AUTH event status 2) and clears it
// when the retry succeeds ~10 ms later; some access points do this on every join. Giving up on
// the first sighting made joins fail at random, depending on whether a poll landed in that window.
#define BADAUTH_GRACE_MS    3000
// The stored key (net/wifi_psk.h; README.md, "The stored key"). Working one out starts this long
// after the connection, when what waited for the network has had its turn, and does this many
// HMACs a pass of the main loop (about 1 ms on a Pico 2 W).
#define PSK_DELAY_MS        3000
#define PSK_SLICE           32
// Announce our address this often while connected (see wifi.h). A device that sends nothing
// stopped receiving broadcasts within a couple of minutes (with power saving on or off), and
// ~20 minutes later the router's ARP entry expired and nobody could reach it. Sending once a
// minute kept broadcasts arriving. One broadcast frame each time.
#define KEEPALIVE_MS        60000
// The link status has no event: looked at this often while joining (the scan's end, the join's
// outcome), and while up (a lost link is seen within this; lwIP's own timers don't need it).
#define JOIN_POLL_US        100000u
#define UP_POLL_US          1000000u

// Broadcom ioctls the driver has no names for (WLC_GET_RATE 12, WLC_GET_PHY_NOISE 135), in its
// encoding: number << 1, bit 0 set for a write.
#define IOCTL_GET_RATE      (12 << 1)
#define IOCTL_GET_PHY_NOISE (135 << 1)

// Several networks may be saved (core/config.h); they are preferred in the order saved. Each
// attempt scans first and picks the network to join from what it saw (net/wifi_pick.h): the
// first saved network in sight that hasn't failed in this round, else one not in sight, by name
// (a hidden network, or out of reach). A network is given up on for the round after
// QUICK_RETRIES + 1 failed attempts, or, when there are others to try, at once on a wrong
// password or if the scan didn't see it. When every network has failed the round starts again
// after wifi_pick_round_delay_ms(). With one network saved this is the same as before there were several.
//
// A network may also have several access points (a mesh, or repeaters), and the device should
// be on the strongest. The chip doesn't see to that: joining by name, it took one at -66 dBm
// with another at -34 dBm in reach in 8 of 12 boots. So the chip joins the chosen network by
// name, and once connected, the access point it chose is compared with the scan; if another of
// the same network was stronger by SWITCH_MARGIN_DB, the device leaves and joins that one by
// address, which takes about 3 s more. A scan can miss an access point, so if it found fewer
// than two of the network's, a second scan runs before the comparison (W_VERIFY).
// Joining by address straight away isn't used: the first such join after boot failed every
// time (the retry worked), and with the scan's channel passed too it never completed.
#define SCAN_TIMEOUT_MS     10000   // a scan takes about 0.5 s
#define SCAN_MAX_APS        12      // access points of our networks remembered per scan
#define SWITCH_MARGIN_DB    10      // readings of one access point vary by a few dB
#define SWITCH_TRIES        2       // moves to a stronger access point per connection
_Static_assert(CONFIG_WIFI_NETS <= WIFI_PICK_MAX_NETS, "one bit per network in failed");

#define MAC_VAR "cur_etheraddr"          // the chip's variable; with its NUL, then the address

typedef enum { W_OFF, W_SCANNING, W_CONNECTING, W_VERIFY, W_UP, W_WAIT } wifi_st_t;

static unsigned failed_rounds;          // rounds of attempts that all failed since the last link

static unsigned round_delay_ms(void) {
    return wifi_pick_round_delay_ms(failed_rounds);
}

// Station mode really up: cyw43_arch_enable_sta_mode() returns nothing, and when the chip's
// bring-up fails it leaves the interface down; every scan and join then fails with
// -CYW43_EPERM until it's enabled again (#535, audit F161).
static bool sta_up(void) {
    return (cyw43_state.itf_state & (1u << CYW43_ITF_STA)) != 0;
}

// The addresses wifi_mac() gives: read from the chip, own_mac before anything was written to it.
static uint8_t own_mac[CONFIG_MAC_LEN], used_mac[CONFIG_MAC_LEN];
static bool mac_known;

// Tries of a request the chip doesn't answer. Each may take 2 s (the driver's own limits), so the
// watchdog is fed before each request here: there are at most seven, and then station mode.
#define MAC_TRIES 3

static int read_mac(uint8_t mac[CONFIG_MAC_LEN]) {
    int err = -1;
    for (unsigned i = 0; err && i < MAC_TRIES; i++) {
        wdog_feed();
        uint8_t buf[sizeof(MAC_VAR) + CONFIG_MAC_LEN] = MAC_VAR;
        err = cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, sizeof(buf), buf, CYW43_ITF_STA);
        if (!err)
            memcpy(mac, buf, CONFIG_MAC_LEN);   // the answer is where the name was
    }
    return err;
}

// Gives the chip the address `want` in place of `now`, which is then what the chip has: the driver
// doesn't say whether the chip took it, so it is asked.
static void change_mac(const uint8_t want[CONFIG_MAC_LEN], uint8_t now[CONFIG_MAC_LEN]) {
    uint8_t buf[sizeof(MAC_VAR) + CONFIG_MAC_LEN] = MAC_VAR;
    memcpy(buf + sizeof(MAC_VAR), want, CONFIG_MAC_LEN);
    wdog_feed();
    int err = cyw43_ioctl(&cyw43_state, CYW43_IOCTL_SET_VAR, sizeof(buf), buf, CYW43_ITF_STA);
    if (read_mac(now) && !err)
        memcpy(now, want, CONFIG_MAC_LEN);      // no answer to that, but it took the request
    char text[WIFI_MAC_TEXT];
    if (memcmp(want, now, CONFIG_MAC_LEN))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the chip didn't take the saved MAC address "
                "('wifi mac') and uses %s", wifi_mac_text(now, text));
}

// Station mode, with the saved MAC address if there is one. The address goes to the chip first:
// starting the station copies cyw43_state.mac into lwIP's interface, and the chip takes another
// address while its radio is down. The first request starts the chip, which is when the driver
// reads its own address.
static void sta_mode(void) {
    static const uint8_t none[CONFIG_MAC_LEN];
    uint8_t now[CONFIG_MAC_LEN];
    int err = read_mac(now);
    if (err) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the chip didn't give its MAC address (%d); an "
                "address saved with 'wifi mac' isn't used", err);
    } else {
        if (!mac_known)
            memcpy(own_mac, now, sizeof(own_mac));
        mac_known = true;
        const uint8_t *want = settings()->wifi_mac;
        if (!memcmp(want, none, sizeof(none)))
            want = own_mac;
        if (memcmp(want, now, sizeof(now)))
            change_mac(want, now);
        memcpy(used_mac, now, sizeof(used_mac));
        cyw43_arch_lwip_begin();
        memcpy(cyw43_state.mac, now, sizeof(cyw43_state.mac));
        cyw43_arch_lwip_end();
    }
    wdog_feed();
    cyw43_arch_enable_sta_mode();
}

bool wifi_mac(uint8_t in_use[CONFIG_MAC_LEN], uint8_t own[CONFIG_MAC_LEN]) {
    if (!mac_known)
        return false;
    memcpy(in_use, used_mac, CONFIG_MAC_LEN);
    memcpy(own, own_mac, CONFIG_MAC_LEN);
    return true;
}

const char *wifi_mac_text(const uint8_t mac[CONFIG_MAC_LEN], char out[WIFI_MAC_TEXT]) {
    snprintf(out, WIFI_MAC_TEXT, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
    return out;
}

bool wifi_chip_up(void) {
    return board_radio_ok() && sta_up();
}

// The hostname sent with DHCP: lwIP keeps the pointer and reads it from its timer, so a copy
// here, written under the lock, not the live setting `hostname set` rewrites (#535, F158).
static char dhcp_hostname[sizeof(((sos_config_t *)0)->hostname)];

static wifi_st_t state = W_OFF;
static absolute_time_t deadline;        // W_CONNECTING: give up; W_WAIT: retry
static absolute_time_t scan_deadline;   // W_SCANNING, W_VERIFY: stop waiting for the scan
static absolute_time_t next_rejoin;
static absolute_time_t badauth_until;   // W_CONNECTING: BADAUTH still showing then = wrong password
static bool badauth_seen;
static bool wpa3_again;                 // this attempt's join with WPA3 was refused once
static unsigned attempt;                // failed attempts since the last connection, + this one
static bool join_with_key;              // the join asked for hands the chip the network's stored key
static wifi_join_t join_how;            // ...and is with WPA2 or WPA3 (a network with a passphrase)
static uint8_t cur_offers;              // WIFI_SEC_*: what cur's access points offered in the scan
// One bit for each network. Not joined when it was last its turn, as only less than WPA3 was on offer and it
// had that before; and: the usual one of WPA2 and WPA3 has failed there, so the other is next
// (wifi_sec_choose()).
static uint32_t wpa3_missing, try_other;
static uint32_t old_only;               // one bit for each: it had only WPA or WEP on offer, and wasn't joined
static wifi_psk_job_t *psk_job;         // W_UP: working the network's key out (heap), or NULL
static bool psk_due;                    // W_UP: to be worked out from psk_at on
static absolute_time_t psk_at;
static uint32_t psk_began_ms, psk_passes;

// The saved networks: a copy of the configuration taken when an attempt begins. The scan
// callback runs in the driver's context (a low-priority interrupt with the threadsafe_background
// architecture), and the console edits the live configuration in place, so neither the callback
// nor a join in progress reads settings() directly. An edit takes effect at the next attempt;
// the console calls wifi_reconnect() after one.
static config_wifi_net_t nets[CONFIG_WIFI_NETS];
static unsigned net_count;
static unsigned cur;                    // the network of this attempt (index into nets)
static bool cur_seen;                   // ...and whether the scan saw it
static uint32_t failed;                 // networks given up on in this round, one bit each
static uint8_t tries[CONFIG_WIFI_NETS]; // failed attempts per network since the last connection
// The network whose DHCP address the interface holds (empty: none yet). The address stays on
// the interface after leaving, and the driver counts the link as up as soon as there's one, so
// joining another network with it would look connected at once, with an address that isn't
// that network's, until DHCP there refused it (and the link seemed lost). Seen on dev-1 going
// from a phone hotspot back to the home network.
static char addr_ssid[CONFIG_SSID_MAX + 1];

// Access points of our networks, as scanned. scan_rx is written by scan_result() in the
// driver's context; the main loop changes it, and copies it to scan_aps, only while holding the
// driver's lock (cyw43_arch_lwip_begin), so a scan still running (past its deadline) can't write
// it halfway through. The driver keeps one callback argument for all scans, not one per scan, so
// results arriving late from a scan started earlier can't be told apart; they are matched
// against the current networks all the same, and an access point heard is one in reach.
static wifi_ap_t scan_rx[SCAN_MAX_APS];
static unsigned scan_rx_count;
static wifi_ap_t scan_aps[SCAN_MAX_APS];    // main loop only: taken by take_scan()
static unsigned scan_count;
static bool prefer_bssid;               // join the scan's strongest by address (see above)
static unsigned switch_tries;
static bool verified;                   // the second scan (W_VERIFY) has run this attempt
static bool join_bssid_set;             // this attempt joins join_bssid, not just the name
static wifi_keywait_t keywait;          // the chip's wait for the first key message, by round
static wifi_addrask_t addrask;          // the request for an address, sent again while joining
static uint8_t join_bssid[6];
static bool keepalive = true;
static absolute_time_t next_keepalive;
static bool started;                    // wifi_start() has run: the chip can scan
// For the `wifi` health check (wifi_counts()).
static uint32_t down_since_s;           // uptime the link was last lost, or Wi-Fi started
static uint32_t drops;                  // link lost while connected, since boot
static uint32_t drop_at_s[WIFI_DROP_TIMES];
static unsigned drop_next, drop_n;
static int32_t join_rssi;
static char chip_ver[128];              // the chip's `ver` answer, read by wifi_start()

// The names of all the networks a scan hears, for Tab at an SSID question (wifi_names_start()).
// Allocated only while one wants them, and freed NAMES_KEEP_MS after the last use if nobody
// says it's done (a question dropped without an answer). Written by scan_result() in the
// driver's context, so the main loop changes or reads it only under the driver's lock.
#define NAMES_KEEP_MS (10 * 60 * 1000)
static wifi_name_t *names;
static unsigned names_count;
static bool names_scanning;             // a scan that feeds names is running
static absolute_time_t names_until;

// `wifi scan`'s access points (wifi_scan_start()): allocated while one runs. scan_result()
// adds to them, in the driver's context, only while stations_collect is set, which the main
// loop changes under the driver's lock; once it's clear the list is the main loop's alone.
#define STATIONS_WAIT_MS 5000           // for another scan to end (one takes under 1 s); then
                                        // SCAN_TIMEOUT_MS for ours
#define SCAN_BSS_VERSION 109            // the record's (wl_bss_info) in this chip firmware
#define SCAN_N_CAP_AT    93             // from the start of cyw43_ev_scan_result_t
#define SCAN_CTL_CH_AT   100
#define SCAN_BSS_AT      12              // where the record starts
#define SCAN_IE_OFF_AT   (SCAN_BSS_AT + 116)     // 2 bytes: its elements, from its start
#define SCAN_IE_LEN_AT   (SCAN_BSS_AT + 120)     // 4 bytes
#define SCAN_BSS_MAX     2048u           // longer than any event
static wifi_station_t *stations;
static unsigned stations_count;
static bool stations_full;
static bool stations_collect;
static bool stations_done;              // ours ended: the list is whole
static bool stations_failed;            // it didn't start, or didn't end in time
static absolute_time_t stations_deadline;

static struct netif *sta(void) {
    return &cyw43_state.netif[CYW43_ITF_STA];
}

// --- static settings (#610) ----------------------------------------------------------------------

static absolute_time_t next_dns_check;  // W_UP: when apply_dns() runs again

static void ip4_from(ip4_addr_t *out, const uint8_t b[4]) {
    IP4_ADDR(out, b[0], b[1], b[2], b[3]);
}

static bool bytes_set(const uint8_t b[4]) {
    return b[0] | b[1] | b[2] | b[3];
}

bool wifi_static_ip(void) {
    return settings()->ip_prefix != 0;
}

bool wifi_static_dns(void) {
    return bytes_set(settings()->dns_servers[0]);
}

// The static address is on the interface: set by the last join (apply_addressing()), and so not
// always what the settings say since a `net ip` without a `wifi connect`.
static bool static_active;

bool wifi_static_ip_active(void) {
    return static_active;
}

// Wi-Fi's DNS servers: the static ones when set; with a static address in use and none set, the
// gateway (a static address has no lease to name any). Otherwise the lease's. Again while the link
// is up, as `net dns` may change them. Under the lwIP lock.
static void apply_dns(void) {
    const sos_config_t *c = settings();
    ip4_addr_t want[DNS_MAX_SERVERS] = {{0}};
    _Static_assert(CONFIG_DNS_SERVERS <= DNS_MAX_SERVERS, "lwIP keeps fewer resolvers");
    if (wifi_static_dns()) {
        for (int i = 0; i < CONFIG_DNS_SERVERS; i++)
            ip4_from(&want[i], c->dns_servers[i]);
    } else if (static_active) {
        ip4_from(&want[0], c->ip_gateway);
    }
    dns_servers_fixed(wifi_static_dns() || static_active ? want : NULL);
}

// At every join, before the link comes up: the address the settings ask for. The driver starts
// DHCP once, when the interface comes up, and a reconnect keeps the interface's address, so the
// choice is made here rather than at "joined, no address yet" (which a reconnect never shows).
// Static: DHCP stopped (a bound lease is released) and the stored address set. Auto after a
// static one: no address, and DHCP started again (it waits for the link). Under the lwIP lock.
static void apply_addressing(void) {
    struct netif *n = sta();
    const struct dhcp *d = netif_dhcp_data(n);
    bool dhcp_on = d && d->state != DHCP_STATE_OFF;
    if (wifi_static_ip()) {
        const sos_config_t *c = settings();
        ip4_addr_t addr, mask, gw;
        ip4_from(&addr, c->ip_addr);
        ip4_from(&gw, c->ip_gateway);
        ip4_addr_set_u32(&mask, lwip_htonl(~0u << (32 - c->ip_prefix)));
        if (dhcp_on)
            dhcp_stop(n);
        netif_set_addr(n, &addr, &mask, &gw);
        static_active = true;
        apply_dns();
    } else if (!dhcp_on) {
        netif_set_addr(n, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
        static_active = false;
        dhcp_start(n);
    } else {
        static_active = false;
    }
}

static uint32_t auth_mode(void) {
    return !nets[cur].password[0] ? CYW43_AUTH_OPEN
         : join_how == WIFI_JOIN_WPA3 ? CYW43_AUTH_WPA3_SAE_AES_PSK : CYW43_AUTH_WPA2_AES_PSK;
}

static wifi_watch_t watch;              // the join request the chip has; under the driver's lock

// What the access point offers, from the elements at the end of the chip's record, which the driver
// has been through too (cyw43_ll_wifi_parse_scan_result()).
static uint8_t scan_offers(const cyw43_ev_scan_result_t *r) {
    const uint8_t *raw = (const uint8_t *)r;
    uint32_t len = r->_0[4], ie_len;
    uint16_t ie_off;
    if (r->_0[3] != SCAN_BSS_VERSION || len > SCAN_BSS_MAX || len < SCAN_IE_LEN_AT + 4 - SCAN_BSS_AT)
        return 0;
    memcpy(&ie_off, raw + SCAN_IE_OFF_AT, sizeof(ie_off));
    memcpy(&ie_len, raw + SCAN_IE_LEN_AT, sizeof(ie_len));
    if (ie_off > len || ie_len > len - ie_off)
        return 0;
    return wifi_sec_read(raw + SCAN_BSS_AT + ie_off, ie_len, r->auth_mode & 1);
}

// A scan result: remember it if it's an access point of one of our networks (the strongest
// reading of each). Runs in the driver's context, which holds the driver's lock meanwhile; it
// reads only nets, which the main loop changes only under that lock (begin_attempt()).
static int scan_result(void *env, const cyw43_ev_scan_result_t *r) {
    (void)env;
    if (!r)
        return 0;
    if (names)                          // every network, for an SSID question's Tab
        wifi_names_add(names, &names_count, r->ssid, r->ssid_len, r->rssi);
    if (stations_collect) {             // every access point, for `wifi scan`
        // The driver's `channel` is the low byte of the chip's chanspec: the middle of the
        // signal, which for an access point 40 MHz wide is not the channel it is on. The
        // chip's record goes on behind the driver's struct in the same event (cyw43_ll.c,
        // cyw43_scan_result_internal_t, 12 bytes into ours): n_cap and ctl_ch, the primary
        // channel. Read only from a record of the version that struct describes, the one
        // this chip firmware sends, and long enough; from another one the middle is shown.
        const uint8_t *raw = (const uint8_t *)r;
        bool known = r->_0[3] == SCAN_BSS_VERSION && r->_0[4] > SCAN_CTL_CH_AT - 12;
        uint8_t channel, second;
        wifi_station_channels(r->channel, known && raw[SCAN_N_CAP_AT],
                              known ? raw[SCAN_CTL_CH_AT] : 0, &channel, &second);
        wifi_stations_add(stations, &stations_count, &stations_full, r->bssid, r->ssid,
                          r->ssid_len, channel, second, scan_offers(r), r->rssi);
    }
    unsigned net;
    for (net = 0; net < net_count; net++)
        if (r->ssid_len == strlen(nets[net].ssid) && !memcmp(r->ssid, nets[net].ssid, r->ssid_len))
            break;
    if (net == net_count)
        return 0;
    unsigned i;
    for (i = 0; i < scan_rx_count; i++)
        if (!memcmp(scan_rx[i].bssid, r->bssid, 6))
            break;
    if (i == SCAN_MAX_APS)
        return 0;
    if (i == scan_rx_count) {
        memcpy(scan_rx[i].bssid, r->bssid, 6);
        scan_rx[i].rssi = r->rssi;
        scan_rx[i].net = (uint8_t)net;
        scan_rx[i].offers = 0;
        scan_rx_count = i + 1;
    } else if (r->rssi > scan_rx[i].rssi) {
        scan_rx[i].rssi = r->rssi;
    }
    scan_rx[i].offers |= scan_offers(r);
    loop_wake(WAKE_NET);                // one of our networks: the poll may join it sooner
    return 0;
}

// Forget the scan results (before a new attempt's scan).
static void clear_scan(void) {
    cyw43_arch_lwip_begin();
    scan_rx_count = 0;
    cyw43_arch_lwip_end();
    scan_count = 0;
}

// Copy the results so far for the main loop to use.
static void take_scan(void) {
    cyw43_arch_lwip_begin();
    scan_count = scan_rx_count;
    memcpy(scan_aps, scan_rx, scan_count * sizeof(scan_aps[0]));
    cyw43_arch_lwip_end();
}

// How many access points of the current network the scan saw.
static unsigned cur_aps(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < scan_count; i++)
        n += scan_aps[i].net == cur;
    return n;
}

// The chip's wait for a message of the key exchange ("bsscfg:sup_wpa_tmo", as the driver sets it
// in cyw43_ll_wifi_join()). Only called while the chip isn't waiting: net/wifi_keywait.h.
static void set_key_wait(unsigned ms) {
    uint8_t buf[32] = "bsscfg:sup_wpa_tmo";
    const size_t n = sizeof("bsscfg:sup_wpa_tmo");
    uint32_t words[2] = {0, ms};        // the chip's first network (the station), the wait
    memcpy(buf + n, words, sizeof(words));
    int err = cyw43_ioctl(&cyw43_state, CYW43_IOCTL_SET_VAR, n + sizeof(words), buf, CYW43_ITF_STA);
    if (err)                            // the driver's own wait stays, or the short one: both work
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "wifi: key wait of %u ms not set (%d)", ms, err);
}

// While joining: is the chip associated and waiting for the keys, is the link up? The driver's
// join state has a flag for each event of a join (cyw43_ctrl.c, WIFI_JOIN_STATE_LINK and _KEYED;
// CMakeLists.txt checks their values), and takes them all back when a round is given up.
#define KEY_WAIT_LINK   0x0400u
#define KEY_WAIT_KEYED  0x0800u
static uint32_t keys_since;             // while up: since when the chip waits for keys, 0: it doesn't

static bool keys_lost(void) {
    if (!nets[cur].password[0])         // an open network has none
        return false;
    cyw43_arch_lwip_begin();
    uint32_t js = cyw43_state.wifi_join_state;
    cyw43_arch_lwip_end();
    return wifi_keywait_lost(&keys_since, to_ms_since_boot(get_absolute_time()),
                             (js & KEY_WAIT_LINK) && !(js & KEY_WAIT_KEYED));
}

// While up, with the link gone: is the chip logging in again by itself, as it does when the key of a WPA3
// connection has had its 12 hours (net/wifi_sec.h)? The address is kept, and the network counts as up.
static bool relogin;
static uint32_t relogin_ms;
static volatile bool sent_away;         // by the access point, or the test command: the chip won't log in by itself

_Static_assert(WIFI_EVENT_LINK == CYW43_EV_LINK && WIFI_EVENT_OF_AP == CYW43_ITF_AP &&
               WIFI_EVENT_DEAUTH_IND == CYW43_EV_DEAUTH_IND && WIFI_EVENT_DISASSOC_IND == CYW43_EV_DISASSOC_IND &&
               WIFI_EVENT_PRUNE == CYW43_EV_PRUNE && WIFI_REASON_RSN == CYW43_REASON_RSN_MISMATCH,
               "the driver's numbers");
#define ASSOC_IND       8u                  // the chip's event: a client has associated, or was refused
#define REASSOC_IND     10u                 // one has associated again
void __real_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev);
void __wrap_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev);
void __wrap_cyw43_cb_process_async_event(void *data, const cyw43_async_event_t *ev) {
    wifi_event_t e = {ev->interface, ev->event_type, ev->status, ev->reason, ev->flags, ev->_1 + 8};
    if (wifi_watch_event(&watch, &e))
        __real_cyw43_cb_process_async_event(data, ev);
    if (ev->interface == CYW43_ITF_STA &&
        (ev->event_type == CYW43_EV_DEAUTH_IND || ev->event_type == CYW43_EV_DISASSOC_IND))
        sent_away = true;
    if (ev->interface == CYW43_ITF_AP && ev->event_type == REASSOC_IND && ev->status == 0)
        wifi_ap_came_back(ev->_1 + 8);      // the event's address
    if (ev->interface == CYW43_ITF_AP && ev->event_type == ASSOC_IND && ev->status == 0)
        wifi_ap_associated(ev->_1 + 8, ev->reason);
}

static bool chip_logs_in(void) {
    if (join_how != WIFI_JOIN_WPA3)
        return false;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    cyw43_arch_lwip_begin();                    // the lock of the driver's events too
    uint32_t js = cyw43_state.wifi_join_state;
    bool first = !relogin;
    if (first)
        relogin_ms = now;
    wifi_relogin_t r = first && (js & 0xf || sent_away) ? WIFI_RELOGIN_NO      // not ended by the chip
                       : wifi_sec_relogin(&js, netif_is_link_up(sta()), now - relogin_ms);
    if (r != WIFI_RELOGIN_NO)
        cyw43_state.wifi_join_state = js;
    if (r == WIFI_RELOGIN_IN)
        netif_set_link_up(sta());
    cyw43_arch_lwip_end();
    relogin = r != WIFI_RELOGIN_NO;
    if (first && relogin)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: the chip has ended the WPA3 connection and logs in again");
    return relogin;
}

static void poll_key_wait(void) {
    cyw43_arch_lwip_begin();
    uint32_t js = cyw43_state.wifi_join_state;
    bool up = netif_is_link_up(sta());
    cyw43_arch_lwip_end();
    unsigned ms = wifi_keywait_poll(&keywait, to_ms_since_boot(get_absolute_time()),
                                    (js & KEY_WAIT_LINK) && !(js & KEY_WAIT_KEYED), up);
    if (ms)
        set_key_wait(ms);
}

// While joining: with the link up and DHCP still asking for an address, its request is sent
// again at the times net/wifi_addrask.h gives (the access point may not have answered the
// first one, sent the instant the link was up). Not with a fixed address, not while DHCP asks
// to keep an address it has, and not once connected: net/dhcp_again.h.
static void poll_address_ask(void) {
    cyw43_arch_lwip_begin();
    if (wifi_addrask_poll(&addrask, to_ms_since_boot(get_absolute_time()),
                          dhcp_again_wanted(sta())))
        dhcp_again(sta());
    cyw43_arch_lwip_end();
}

// The board's owner secret, which the keys' check values are made with; NULL if it has none.
static const uint8_t *owner_secret(void) {
    return settings_has_owner_secret() ? settings_owner_secret() : NULL;
}

// Ask the chip to join: the access point chosen by the scan, or any with the network's name.
static int join(void) {
    const config_wifi_net_t *n = &nets[cur];
    cyw43_arch_lwip_begin();
    apply_addressing();
    cyw43_arch_lwip_end();
    // The stored key goes to the chip as 64 hex digits where the passphrase would: one digit more
    // than a passphrase may have, which is how the chip tells them apart. It then has nothing to
    // work out.
    char hex[WIFI_PSK_HEX_LEN + 1];
    const char *secret = n->password;
    if (join_with_key) {
        wifi_psk_hex(n->psk, hex);
        secret = hex;
    }
    cyw43_arch_lwip_begin();
    wifi_watch_join(&watch);
    cyw43_arch_lwip_end();
    // No channel is passed: with the scan's channel (cyw43_wifi_join's last argument) the join
    // never completed on this chip firmware.
    int err = join_bssid_set
        ? cyw43_arch_wifi_connect_bssid_async(n->ssid, join_bssid, secret, auth_mode())
        : cyw43_arch_wifi_connect_async(n->ssid, secret, auth_mode());
    wifi_psk_wipe(hex, sizeof(hex));
    // The driver set the chip's wait for the first key message to its 5 s with the request; the
    // first round gets the short one (net/wifi_keywait.h). The association is 0.7 s away at least.
    if (!err)
        set_key_wait(wifi_keywait_join(&keywait));
    addrask = (wifi_addrask_t){0};      // the link is down: no wait for an address is running
    return err;
}

// Log the access points the scan saw of the current network.
static void log_aps(void) {
    char list[SCAN_MAX_APS * 28 + 1];
    size_t used = 0;
    list[0] = '\0';
    for (unsigned i = 0; i < scan_count && used < sizeof(list) - 1; i++) {
        if (scan_aps[i].net != cur)
            continue;
        const uint8_t *b = scan_aps[i].bssid;
        int len = snprintf(list + used, sizeof(list) - used,
                           "%s%02x:%02x:%02x:%02x:%02x:%02x %d dBm", used ? ", " : "",
                           b[0], b[1], b[2], b[3], b[4], b[5], (int)scan_aps[i].rssi);
        // Cut short (an odd signal value takes more room): stop, don't run past the end.
        used = len < 0 || (size_t)len >= sizeof(list) - used ? sizeof(list) - 1
                                                             : used + (size_t)len;
    }
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: access points of '%s': %s", nets[cur].ssid, list);
}

// Joining another network than the one the address is from: drop the address and the lease,
// so the link counts as up only once DHCP there has given one. (The same network again keeps
// it: DHCP asks to keep the address, and connections on it may survive.)
// An address without a network is from a join that was ended before it counted as connected.
static void forget_address_unless_same_network(void) {
    if (addr_ssid[0] && !strcmp(addr_ssid, nets[cur].ssid))
        return;
    cyw43_arch_lwip_begin();
    if (!addr_ssid[0] && ip4_addr_isany(netif_ip4_addr(sta()))) {
        cyw43_arch_lwip_end();
        return;
    }
    dhcp_release_and_stop(sta());       // removes the address; not associated, so nothing is sent
    dhcp_start(sta());                  // starts over (discover) once the link is up
    cyw43_arch_lwip_end();
    addr_ssid[0] = '\0';
}

static void request_join(void);
static void retry_later(const char *why, bool wrong_password);      // why: for the log, or NULL: it has it

// WPA2 or WPA3, for the network just picked. False: not at all, and the next attempt is arranged.
static bool choose_security(void) {
    cur_offers = 0;
    for (unsigned i = 0; i < scan_count; i++)
        if (scan_aps[i].net == cur)
            cur_offers |= scan_aps[i].offers;
    join_how = WIFI_JOIN_WPA2;
    if (cur_offers == WIFI_SEC_OLD) {
        if (!(old_only >> cur & 1))
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: '%s' offers only WPA or WEP, which isn't supported",
                    nets[cur].ssid);
        old_only |= 1u << cur;
        wpa3_missing &= ~(1u << cur);
        retry_later(NULL, true);
        return false;
    }
    old_only &= ~(1u << cur);
    if (!nets[cur].password[0])
        return true;
    join_how = wifi_sec_choose(cur_offers, nets[cur].wpa3, try_other >> cur & 1);
    if (join_how == WIFI_JOIN_NOT) {
        wpa3_missing |= 1u << cur;
        retry_later("no WPA3 on offer, with which it was joined before", true);
        return false;
    }
    wpa3_missing &= ~(1u << cur);
    scan_count = wifi_sec_keep(scan_aps, scan_count, cur, join_how);
    return true;
}

static void start_join(void) {
    join_bssid_set = prefer_bssid;      // move_to_strongest() chose join_bssid, in nets[cur]
    if (!prefer_bssid) {
        int pick = wifi_pick(scan_aps, scan_count, net_count, failed);
        if (pick < 0) {                 // can't happen: retry_later() starts a new round
            failed = 0;
            pick = wifi_pick(scan_aps, scan_count, net_count, failed);
        }
        cur = (unsigned)pick;
        cur_seen = wifi_pick_seen(scan_aps, scan_count, cur);
        if (net_count > 1)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
                    "wifi: trying '%s' (saved network %u of %u)", nets[cur].ssid,
                    cur + 1, net_count);
        if (cur_seen)
            log_aps();
        else            // not seen (out of reach, or a hidden network): the chip looks for it by name
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
                    "wifi: '%s' not seen in the scan", nets[cur].ssid);
        forget_address_unless_same_network();
        if (!choose_security())
            return;
    } else if (nets[cur].password[0]) {     // as this network was joined before
        scan_count = wifi_sec_keep(scan_aps, scan_count, cur, join_how);
    }
    // With the key saved for this name and passphrase on this board, if there is one.
    // WPA3 has no such key, and takes the passphrase.
    wpa3_again = false;
    join_with_key = join_how == WIFI_JOIN_WPA2 && wifi_psk_usable(owner_secret(), &nets[cur]);
    request_join();
}

// The stored key was refused where the passphrase would have been "wrong password". Nothing
// says which of the two is wrong, so the key goes, here and in the settings, and the passphrase
// gets its one try, which ends as it always did. After a connection with it the key is worked
// out again.
static const char *drop_key_change(sos_config_t *cfg, void *arg) {
    return config_wifi_clear_psk(cfg, arg) ? NULL : "no such network";
}

static void key_refused(void) {
    bool held;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "wifi: the stored key of '%s' was refused; trying the password", nets[cur].ssid);
    cyw43_arch_lwip_begin();            // as every change of nets (scan_result() reads it)
    wifi_psk_wipe(nets[cur].psk, sizeof(nets[cur].psk));
    wifi_psk_wipe(nets[cur].psk_check, sizeof(nets[cur].psk_check));
    cyw43_arch_lwip_end();
    // If it can't be saved it is gone until the restart all the same (settings_take_away()).
    settings_take_away(drop_key_change, nets[cur].ssid, &held);
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    join_with_key = false;
    request_join();
}

// A join with WPA3 was refused: once more, at once. The chip keeps the key of its last WPA3 connection
// with an access point and comes with that first. One that has started over since doesn't know it, and the
// join fails whatever the password; by that the chip forgets the key (src/net/README.md, "WPA2 or WPA3").
static bool wpa3_once_more(void) {
    if (wpa3_again || auth_mode() != CYW43_AUTH_WPA3_SAE_AES_PSK)
        return false;
    wpa3_again = true;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: '%s' refused the join with WPA3; once more", nets[cur].ssid);
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    request_join();
    return true;
}

static void request_join(void) {
    int err = join();
    if (err) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: connect request failed (%d)", err);
        failed_rounds++;
        state = W_WAIT;
        deadline = make_timeout_time_ms(round_delay_ms());
        return;
    }
    state = W_CONNECTING;
    deadline = make_timeout_time_ms(CONNECT_TIMEOUT_MS);
    next_rejoin = make_timeout_time_ms(REJOIN_INTERVAL_MS);
    badauth_seen = false;
}

// Forget which networks failed: after a connection, or when the saved networks change.
static void reset_failures(void) {
    failed = 0;
    failed_rounds = 0;
    try_other = 0;
    memset(tries, 0, sizeof(tries));
}


// --- working a network's key out (net/wifi_psk.h) -------------------------------------------------
// While connected only, and from the passphrase that has just been accepted: a key is never
// saved for a passphrase the access point hasn't taken. The job reads nets[cur] when it begins
// and when it ends, so it is dropped before nets changes (begin_attempt()).

static void psk_drop(void) {
    if (psk_job) {
        wifi_psk_abort(psk_job);
        heap_release(HEAP_WIFI, psk_job);
        psk_job = NULL;
    }
    psk_due = false;
}

typedef struct {
    const config_wifi_net_t *net;
    uint8_t psk[WIFI_PSK_LEN], check[WIFI_PSK_CHECK_LEN];
} psk_save_t;

static const char *save_key_change(sos_config_t *cfg, void *arg) {
    const psk_save_t *s = arg;
    return config_wifi_set_psk(cfg, s->net->ssid, s->net->password, s->psk, s->check)
               ? NULL : "the network has changed";
}

static const char *save_wpa3_change(sos_config_t *cfg, void *arg) {
    const config_wifi_net_t *n = arg;
    return config_wifi_set_wpa3(cfg, n->ssid, n->password) ? NULL : "the network has changed";
}

// Connected with WPA3: from now on this network is joined with nothing less (net/wifi_sec.h).
static void save_wpa3(void) {
    const char *err = settings_change(save_wpa3_change, &nets[cur]);
    if (err) {                          // the next connection tries again
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: that '%s' has WPA3 isn't saved: %s",
                nets[cur].ssid, err);
        return;
    }
    cyw43_arch_lwip_begin();            // as in the settings, or the next attempt sees a change
    nets[cur].wpa3 = 1;
    wifi_psk_wipe(nets[cur].psk, sizeof(nets[cur].psk));
    wifi_psk_wipe(nets[cur].psk_check, sizeof(nets[cur].psk_check));
    cyw43_arch_lwip_end();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: '%s' is joined with WPA3 only from now on",
            nets[cur].ssid);
}

// One pass of the main loop while connected.
static void psk_advance(void) {
    if (psk_due && !psk_job && time_reached(psk_at)) {
        psk_due = false;
        if (join_how == WIFI_JOIN_WPA3) {
            save_wpa3();
            return;
        }
        // Not for a key that couldn't be saved or checked: on trial, without an owner secret.
        if (!wifi_psk_wanted(owner_secret(), settings_may_save() == NULL, &nets[cur]))
            return;
        psk_job = heap_alloc_in(HEAP_WIFI, HEAP_INTERNAL, sizeof(*psk_job));   // it holds secrets
        if (!psk_job) {                 // the connection is none the worse; joins stay slow
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: no memory to work out the key of '%s' "
                    "now; after the next connection it is tried again", nets[cur].ssid);
            return;
        }
        if (!wifi_psk_start(psk_job, nets[cur].password, nets[cur].ssid))
            psk_drop();
        psk_began_ms = to_ms_since_boot(get_absolute_time());
        psk_passes = 0;
    }
    if (!psk_job)
        return;
    psk_passes++;
    if (!wifi_psk_step(psk_job, PSK_SLICE))
        return;
    psk_save_t s = {.net = &nets[cur]};
    const char *err = "it failed";
    if (wifi_psk_finish(psk_job, s.psk) && settings_has_owner_secret() &&
        wifi_psk_check(settings_owner_secret(), nets[cur].ssid, nets[cur].password, s.psk, s.check))
        err = settings_change(save_key_change, &s);
    psk_drop();
    if (!err) {
        // The join after a lost link takes it from here; the next attempt from the settings.
        cyw43_arch_lwip_begin();
        memcpy(nets[cur].psk, s.psk, sizeof(s.psk));
        memcpy(nets[cur].psk_check, s.check, sizeof(s.check));
        cyw43_arch_lwip_end();
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: the key of '%s' is stored (worked out in "
                "%u ms, %u passes)", nets[cur].ssid,
                (unsigned)(to_ms_since_boot(get_absolute_time()) - psk_began_ms),
                (unsigned)psk_passes);
    } else {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: no key stored for '%s': %s",
                nets[cur].ssid, err);
    }
    wifi_psk_wipe(&s, sizeof(s));
}

// Take the saved networks into nets[], which the scan's callback reads: under the driver's
// lock (a scan past its deadline may still be running). True if any of them, or their number,
// isn't what it was. One record at a time, so that passphrases and keys have no third place in
// RAM; in a function of its own, so that the record is off the stack before the join.
static __attribute__((noinline)) bool take_networks(const sos_config_t *c, unsigned count) {
    config_wifi_net_t one;
    cyw43_arch_lwip_begin();
    bool changed = count != net_count;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        memset(&one, 0, sizeof(one));   // past the count: empty, as nets[] is there
        if (i < count)
            config_wifi_get(c, i, &one);
        if (memcmp(&one, &nets[i], sizeof(one))) {
            changed = true;
            memcpy(&nets[i], &one, sizeof(one));
        }
    }
    net_count = count;
    cyw43_arch_lwip_end();
    wifi_psk_wipe(&one, sizeof(one));
    return changed;
}

// Their passphrases and keys go from here too: take_networks() has them again when they are needed.
static void drop_networks(void) {
    cyw43_arch_lwip_begin();
    wifi_psk_wipe(nets, sizeof(nets));
    net_count = 0;
    cyw43_arch_lwip_end();
}

// While the board runs a network of its own, or has none saved, the station has none: no address either,
// or the routes, the tunnel and the board's own network would still count with it.
static void be_quiet(void) {
    drop_networks();
    struct netif *n = sta();
    cyw43_arch_lwip_begin();
    dhcp_release_and_stop(n);
    netif_set_addr(n, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
    cyw43_arch_lwip_end();
    static_active = false;
    addr_ssid[0] = '\0';
    state = W_OFF;
}

static void begin_attempt(void) {
    const sos_config_t *c = settings();
    unsigned count = config_wifi_count(c);
    psk_drop();                         // it reads nets, which changes below
    if (!count) {
        drop_networks();
        state = W_OFF;
        if (!wifi_ap_alone()) {
            be_quiet();
            return;
        }
    }
    attempt++;
    if (!sta_up()) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the radio didn't start; starting it again");
        sta_mode();
        if (!sta_up()) {
            failed_rounds++;
            state = W_WAIT;
            deadline = make_timeout_time_ms(round_delay_ms());
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the radio still isn't up; retrying in "
                    "%u s", round_delay_ms() / 1000);
            return;
        }
        wifi_apply_power();             // enabling sets the SDK's default power mode again
    }
    if (wifi_ap_alone()) {              // on the same radio: a join or a scan would drop its clients
        be_quiet();
        return;
    }
    if (take_networks(c, count)) {      // the failures counted were for other networks
        reset_failures();
        wpa3_missing = old_only = 0;
        prefer_bssid = false;
    }
    // The hostname is sent with DHCP requests (lwIP keeps the pointer): a copy, under the lock.
    cyw43_arch_lwip_begin();
    snprintf(dhcp_hostname, sizeof(dhcp_hostname), "%s", c->hostname);
    netif_set_hostname(sta(), dhcp_hostname);
    cyw43_arch_lwip_end();
    if (net_count == 1)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                "wifi: connecting to '%s' (attempt %u)", nets[0].ssid, attempt);
    else
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                "wifi: looking for %u saved networks (attempt %u)", net_count,
                attempt);
    clear_scan();
    verified = false;
    cyw43_wifi_scan_options_t opts = {0};
    if (cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_result) != 0) {
        start_join();                   // no scan: join by name
        return;
    }
    state = W_SCANNING;
    scan_deadline = make_timeout_time_ms(SCAN_TIMEOUT_MS);
}

// Connected: if the scan saw a clearly stronger access point of this network than the one the
// chip joined, move to it. True if it has started doing so.
static bool move_to_strongest(void) {
    uint8_t now[6];
    bool moving = false;
    int best = wifi_pick_strongest(scan_aps, scan_count, cur);
    unsigned mine;
    if (cur_aps() >= 2 && cyw43_wifi_get_bssid(&cyw43_state, now) == 0) {
        for (mine = 0; mine < scan_count; mine++)
            if (scan_aps[mine].net == cur && !memcmp(scan_aps[mine].bssid, now, 6))
                break;
        // mine == scan_count: joined one the scan missed, so there's nothing to compare.
        if (mine < scan_count && (int)mine != best && switch_tries < SWITCH_TRIES &&
            scan_aps[best].rssi - scan_aps[mine].rssi >= SWITCH_MARGIN_DB) {
            const uint8_t *b = scan_aps[best].bssid;
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                    "wifi: joined %02x:%02x:%02x:%02x:%02x:%02x (%d dBm), but "
                    "%02x:%02x:%02x:%02x:%02x:%02x is stronger (%d dBm); moving to it",
                    now[0], now[1], now[2], now[3], now[4], now[5], (int)scan_aps[mine].rssi,
                    b[0], b[1], b[2], b[3], b[4], b[5], (int)scan_aps[best].rssi);
            switch_tries++;
            memcpy(join_bssid, b, 6);
            moving = true;
        }
    }
    prefer_bssid = moving;
    if (moving) {
        // Straight to the join: the target is known, and a new scan might miss it.
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        clear_scan();
        verified = true;
        start_join();
    }
    return moving;
}

static void connected(void) {
    char ip[16];
    loop_wake(WAKE_NET);                // jobs that wait for the network
    cyw43_arch_lwip_begin();
    apply_dns();
    ip4addr_ntoa_r(netif_ip4_addr(sta()), ip, sizeof(ip));
    cyw43_arch_lwip_end();
    uint8_t b[6] = {0};
    int32_t rssi = 0;
    cyw43_wifi_get_bssid(&cyw43_state, b);
    cyw43_wifi_get_rssi(&cyw43_state, &rssi);
    join_rssi = rssi;
    // Each time the link comes up, so a chip that was started again has them too. A reconnect
    // alone keeps them (seen on a Pico 2 W), and before the link is up no frame of ours is
    // aggregated.
    wifi_apply_retries();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi: connected to '%s', ip %s (access point "
            "%02x:%02x:%02x:%02x:%02x:%02x, %d dBm)%s", nets[cur].ssid, ip, b[0], b[1], b[2], b[3],
            b[4], b[5], (int)rssi, join_how == WIFI_JOIN_WPA3 ? " with WPA3" : "");
    state = W_UP;
    relogin = sent_away = false;
    attempt = 0;
    uint32_t other = try_other;         // kept, or a network whose WPA3 fails would lose its turn with WPA2
    reset_failures();                   // each time the board gets into another one
    try_other = other;
    strcpy(addr_ssid, nets[cur].ssid);
    next_keepalive = make_timeout_time_ms(KEEPALIVE_MS);
    // Joined with the passphrase: its key is worked out and stored, for the joins to come; or, with
    // WPA3, that it was.
    psk_due = nets[cur].password[0] && (join_how == WIFI_JOIN_WPA3 ? !nets[cur].wpa3 : !join_with_key);
    psk_at = make_timeout_time_ms(PSK_DELAY_MS);
}

// The attempt failed. wrong_password: the access point said so (not a timeout).
static void retry_later(const char *why, bool wrong_password) {
    // WPA3 that never worked there, and WPA2 is on offer: that next, in the same turn.
    if (join_how == WIFI_JOIN_WPA3 && nets[cur].password[0] && !nets[cur].wpa3 && cur_offers & WIFI_SEC_WPA2) {
        try_other |= 1u << cur;
        prefer_bssid = false;           // or start_join() keeps to that access point, and to WPA3
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: '%s' with WPA3: %s; trying WPA2", nets[cur].ssid,
                why ? why : "failed");
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        state = W_WAIT;
        deadline = make_timeout_time_ms(QUICK_RETRY_DELAY_MS);
        return;
    }
    if (tries[cur] < UINT8_MAX)
        tries[cur]++;
    // Give the network up for this round? With others to try, a wrong password or a network
    // not in sight is not worth retrying straight away.
    bool give_up = tries[cur] > QUICK_RETRIES ||
                   (net_count > 1 && (wrong_password || !cur_seen));
    if (give_up)
        failed |= 1u << cur;
    if (give_up && (!cur_offers || cur_offers & WIFI_SEC_WPA3))     // hidden, out of reach, or WPA2 failed too
        try_other ^= 1u << cur;
    bool round_over = failed == (1u << net_count) - 1;
    if (round_over) {
        failed = 0;
        failed_rounds++;
    }
    // Joining by address keeps failing, or the network is given up for another: back to
    // joining by name.
    if (prefer_bssid && (attempt > QUICK_RETRIES + 1 || (net_count > 1 && give_up)))
        prefer_bssid = false;
    // The first failures are often transient (see QUICK_RETRIES), so retry those soon, and
    // move on to the next network soon too. Wait longer once every network has failed.
    unsigned delay_ms = round_over ? round_delay_ms() : QUICK_RETRY_DELAY_MS;
    if (!why)
        ;
    else if (net_count > 1 && give_up && !round_over)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: '%s': %s; trying the next network in %u s",
                nets[cur].ssid, why, delay_ms / 1000);
    else
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "wifi: %s; retrying in %u s", why, delay_ms / 1000);
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    state = W_WAIT;
    deadline = make_timeout_time_ms(delay_ms);
}

// The access point refused the password. A network that was joined with WPA3 before took this very one, so
// it gets the tries of a passing failure: an access point that hasn't noticed that the board was gone
// refuses it for a while (docs/design/access-point.md §3.3).
static void password_refused(void) {
    if (auth_mode() != CYW43_AUTH_WPA3_SAE_AES_PSK)
        retry_later("wrong password", true);
    else if (nets[cur].wpa3)
        retry_later("refused, though this password was right before", false);
    else
        retry_later("refused, probably a wrong password", true);
}

void wifi_stop(void) {
    wifi_ap_stop();
    if (board_radio_ok())
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
}

bool wifi_leave_for_restart(void) {
    bool stopped = wifi_ap_stop();      // its clients look for it again at once
    if (stopped)
        wdog_feed();                    // a chip that doesn't answer took its time once already
    // Only with something to leave: a join under way or done. Before wifi_start(), with no saved
    // network, between attempts or while scanning the chip is on no network, and it is not asked.
    if (!board_radio_ok() || !sta_up() ||
        (state != W_CONNECTING && state != W_VERIFY && state != W_UP))
        return stopped;
    // One request to the chip. The driver's waits are limited: up to 1 s until the chip lets it
    // send (cyw43_ll.c, the stall loop) and up to 1 s for the answer (CYW43_IOCTL_TIMEOUT_US, as
    // the SDK's cyw43_configport.h sets it). A chip that doesn't take it is no reason not to
    // restart.
    return cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA) == 0 || stopped;
}

void wifi_apply_power(void) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return;
    // On: the SDK's default (PM2: the radio sleeps between beacons after 200 ms without traffic).
    // Off: the radio stays awake.
    bool on = settings()->wifi_powersave;
    int err = cyw43_wifi_pm(&cyw43_state, on ? CYW43_PERFORMANCE_PM : CYW43_NONE_PM);
    if (err)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "wifi: setting power saving %s failed (%d)", on ? "on" : "off", err);
}

bool wifi_apply_retries(void) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546): no chip to tell
        return true;
    // Read back: the chip answers a value it doesn't take with success and keeps the one it had.
    uint32_t want = config_wifi_retries(settings()), got = 0;
    int err = wifi_iovar_set("ampdu_retry_limit", want);
    if (!err)
        err = wifi_iovar_get("ampdu_retry_limit", &got);
    if (err) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "wifi: setting %u tries of a frame failed (%d)", (unsigned)want, err);
        return false;
    }
    if (got != want) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the chip didn't take %u tries of a frame, "
                "it has %u", (unsigned)want, (unsigned)got);
        return false;
    }
    return true;
}

uint32_t wifi_country_code(void) {
    const char *c = settings()->wifi_country;
    return c[0] ? CYW43_COUNTRY(c[0], c[1], 0) : CYW43_COUNTRY_WORLDWIDE;
}

// The driver doesn't check that the chip took the country: one it doesn't know (UK for GB, say)
// is ignored without a word, and the chip stays on its own default. Say so.
static void check_country(void) {
    const char *want = settings()->wifi_country;
    uint32_t got = 0;
    if (!want[0] || wifi_iovar_get("country", &got) != 0)
        return;
    if ((got & 0xffff) != (wifi_country_code() & 0xffff))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "wifi: the chip doesn't know country %s and uses %c%c; "
                "change it with 'wifi country'", want,
                (got & 0x7f) >= 0x20 ? (int)(got & 0x7f) : '?',
                (got >> 8 & 0x7f) >= 0x20 ? (int)(got >> 8 & 0x7f) : '?');
}

static uint32_t uptime_s(void) {
    return (uint32_t)(time_us_64() / 1000000);
}

// The chip's build line ("wl0: Nov 29 2021 22:50:20 version 7.95.49 (2271bb6 CY) FWID 01-..."),
// once: the `wifi` health check shows the version. The request goes in the buffer the answer uses.
static void read_version(void) {
    uint8_t buf[sizeof(chip_ver)] = "ver";
    if (cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, sizeof(buf), buf, CYW43_ITF_STA) != 0) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "wifi: the chip didn't give its firmware version");
        return;
    }
    buf[sizeof(buf) - 1] = '\0';
    size_t n = 0;
    while (buf[n] >= 0x20 && buf[n] < 0x7f)     // one line, printable
        n++;
    memcpy(chip_ver, buf, n);
    chip_ver[n] = '\0';
}

void wifi_start(void) {
#ifdef SOS_TEST_WIFI_STA_FAIL
    // TEST ONLY: the first bring-up "fails" (station mode left down), as a radio that didn't
    // start would leave it; begin_attempt() must notice and start it (#535).
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: TEST: station mode not enabled at start");
#else
    sta_mode();                     // sets the SDK's default power mode
#endif
    started = true;
    down_since_s = uptime_s();
    read_version();
    check_country();
    wifi_apply_power();
    attempt = 0;
    begin_attempt();
    if (state == W_OFF && !wifi_ap_alone())
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                "wifi: no network configured (use 'setup' or 'wifi set' on the console)");
}

void wifi_reconnect(void) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return;
    if (state == W_UP)
        down_since_s = uptime_s();  // asked for: not a drop
    if (state != W_OFF)
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    attempt = 0;
    prefer_bssid = false;
    switch_tries = 0;
    reset_failures();               // every network gets its chance again, the first one first
    begin_attempt();
}

void wifi_names_start(void) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return;
    if (!started || wifi_ap_alone())
        return;
    if (!names) {
        wifi_name_t *n = heap_zalloc(HEAP_WIFI, WIFI_NAMES_MAX * sizeof(*n));
        if (!n)
            return;
        cyw43_arch_lwip_begin();
        names = n;
        names_count = 0;
        cyw43_arch_lwip_end();
    }
    names_until = make_timeout_time_ms(NAMES_KEEP_MS);
    // A scan of the connection's own already running feeds the names too (one callback for
    // all scans). Ours running makes a connection attempt meanwhile join by name, unscanned.
    cyw43_wifi_scan_options_t opts = {0};
    names_scanning = cyw43_wifi_scan_active(&cyw43_state) ||
                     cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_result) == 0;
}

bool wifi_names_each(void (*fn)(const char *ssid, int rssi, void *arg), void *arg) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return false;
    wifi_name_t copy[WIFI_NAMES_MAX];   // 576 bytes: fn may take its time, and print
    unsigned n = 0;
    cyw43_arch_lwip_begin();
    if (names) {
        n = names_count;
        memcpy(copy, names, n * sizeof(copy[0]));
    }
    cyw43_arch_lwip_end();
    if (!names)
        return false;
    names_until = make_timeout_time_ms(NAMES_KEEP_MS);
    for (unsigned i = 0; i < n; i++)
        fn(copy[i].ssid, copy[i].rssi, arg);
    return names_scanning && cyw43_wifi_scan_active(&cyw43_state);
}

bool wifi_names_active(void) {
    return names != NULL;
}

void wifi_names_stop(void) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return;
    cyw43_arch_lwip_begin();
    wifi_name_t *n = names;
    names = NULL;
    names_count = 0;
    cyw43_arch_lwip_end();
    names_scanning = false;
    heap_release(HEAP_WIFI, n);
}

const char *wifi_scan_start(void) {
    if (wifi_ap_alone())
        return "the board runs its own network, and a scan would drop its clients ('wifi ap')";
    return wifi_scan_start_for_ap();
}

const char *wifi_scan_start_for_ap(void) {
    if (!board_radio_ok() || !started)  // the chip's driver didn't start (#546), or Wi-Fi is off
        return "Wi-Fi isn't running";
    if (stations)
        return "another scan is running";
    stations = heap_zalloc(HEAP_WIFI, WIFI_STATIONS_MAX * sizeof(*stations));
    if (!stations)
        return "out of memory";
    stations_count = 0;
    stations_full = false;
    stations_done = false;
    stations_failed = false;
    stations_deadline = make_timeout_time_ms(STATIONS_WAIT_MS);
    return NULL;
}

static void stations_closed(void) {
    cyw43_arch_lwip_begin();
    stations_collect = false;
    cyw43_arch_lwip_end();
}

// Move the list's scan on. wifi_poll() does it too, so that a job nobody steps (stopped with
// Ctrl-Z) doesn't go on collecting from every later scan.
static void stations_advance(void) {
    if (!stations || stations_done || stations_failed)
        return;
    bool active = cyw43_wifi_scan_active(&cyw43_state);
    if (stations_collect) {             // ours runs
        if (!active)
            stations_done = true;
        else if (time_reached(stations_deadline))
            stations_failed = true;
        if (stations_done || stations_failed)
            stations_closed();
        return;
    }
    // Wait for a scan that runs to end, but not for ever: the driver takes a scan for running
    // until the chip reports its end, also one the chip never took (cyw43_ll_wifi_scan()
    // returns 0 whatever the chip said). Starting ours then asks the chip again.
    if (active && !time_reached(stations_deadline))
        return;
    cyw43_arch_lwip_begin();
    stations_collect = true;
    cyw43_arch_lwip_end();
    cyw43_wifi_scan_options_t opts = {0};
    if (cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_result) != 0) {
        stations_closed();
        stations_failed = true;
        return;
    }
    stations_deadline = make_timeout_time_ms(SCAN_TIMEOUT_MS);
}

wifi_scan_t wifi_scan_step(void) {
    stations_advance();
    if (!stations || stations_failed)
        return WIFI_SCAN_FAILED;
    return stations_done ? WIFI_SCAN_DONE : WIFI_SCAN_RUNNING;
}

const wifi_station_t *wifi_scan_results(unsigned *count, bool *full) {
    *count = stations_done ? stations_count : 0;
    *full = stations_done && stations_full;
    return stations;
}

void wifi_scan_stop(void) {
    if (!stations)
        return;
    stations_closed();
    heap_release(HEAP_WIFI, stations);
    stations = NULL;
    stations_done = false;
    stations_failed = false;
}

// The next pass by the time wifi_poll() has something to do (wake-on-event.md §2.1).
static void poll_due(void) {
    uint64_t now = time_us_64();
    if (names)
        loop_due(to_us_since_boot(names_until));
    if (names_scanning || (stations && !stations_done && !stations_failed))
        loop_due(now + JOIN_POLL_US);
    switch (state) {
    case W_OFF:
        break;
    case W_WAIT:
        loop_due(to_us_since_boot(deadline));
        break;
    case W_UP:
        loop_due(now + UP_POLL_US);
        if (wifi_static_dns() || static_active)
            loop_due(to_us_since_boot(next_dns_check));
        if (keepalive)
            loop_due(to_us_since_boot(next_keepalive));
        if (psk_job)
            loop_due_now();             // the next slice, after everything else has had its pass
        else if (psk_due)
            loop_due(to_us_since_boot(psk_at));
        break;
    default: {                          // scanning, joining, verifying: the deadlines are later
        loop_due(now + JOIN_POLL_US);
        uint32_t ask = state == W_CONNECTING
            ? wifi_addrask_due(&addrask, to_ms_since_boot(get_absolute_time())) : UINT32_MAX;
        if (ask < JOIN_POLL_US / 1000u)
            loop_due(now + ask * 1000u);
        break;
    }
    }
}

void wifi_poll(void) {
    int link;
    if (names_scanning && !cyw43_wifi_scan_active(&cyw43_state))
        names_scanning = false;
    if (names && time_reached(names_until))
        wifi_names_stop();
    stations_advance();
    switch (state) {
    case W_OFF:
        break;
    case W_SCANNING:
        if (!cyw43_wifi_scan_active(&cyw43_state) || time_reached(scan_deadline)) {
            take_scan();
            start_join();
        }
        break;
    case W_CONNECTING:
        link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        // After the status: a link that `link` has seen up is up for this look as well, so this
        // state isn't left for W_VERIFY or W_UP with the short wait still in the chip. (A link
        // that drops between the two reads is found lost in W_UP, and the new join sets it.)
        poll_key_wait();
        poll_address_ask();
        if (link != CYW43_LINK_BADAUTH)
            badauth_seen = false;
        else if (!badauth_seen) {
            badauth_seen = true;
            badauth_until = make_timeout_time_ms(BADAUTH_GRACE_MS);
        }
        if (link == CYW43_LINK_UP) {
            // A scan that found one access point may have missed another: look once more.
            cyw43_wifi_scan_options_t opts = {0};
            if (cur_aps() < 2 && !verified &&
                cyw43_wifi_scan(&cyw43_state, &opts, NULL, scan_result) == 0) {
                verified = true;
                state = W_VERIFY;       // the attempt's own deadline stays as it is
                scan_deadline = make_timeout_time_ms(SCAN_TIMEOUT_MS);
            } else if (!move_to_strongest()) {
                connected();
            }
        } else if (link == CYW43_LINK_BADAUTH && time_reached(badauth_until)) {
            if (join_with_key)
                key_refused();
            else if (!wpa3_once_more())
                password_refused();
        } else if (link == CYW43_LINK_FAIL) {
            // With WPA3 that is how a wrong password mostly ends.
            if (auth_mode() != CYW43_AUTH_WPA3_SAE_AES_PSK)
                retry_later("connection failed", false);
            else if (!wpa3_once_more())
                password_refused();
        } else if (time_reached(deadline)) {
            retry_later("no connection within 30 s", false);
        } else if (link == CYW43_LINK_NONET && time_reached(next_rejoin)) {
            // Network not found (yet): the join has ended, so ask again until the deadline.
            join();
            next_rejoin = make_timeout_time_ms(REJOIN_INTERVAL_MS);
        }
        break;
    case W_VERIFY:
        if (!cyw43_wifi_scan_active(&cyw43_state) || time_reached(scan_deadline)) {
            take_scan();
            if (nets[cur].password[0])
                scan_count = wifi_sec_keep(scan_aps, scan_count, cur, join_how);
            state = W_CONNECTING;       // the link is checked again there
            if (cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP &&
                !move_to_strongest())
                connected();
        }
        break;
    case W_UP:
        link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (link == CYW43_LINK_UP)
            psk_advance();
        if (link == CYW43_LINK_UP && relogin) {
            relogin = false;
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "wifi: logged in again after %u ms",
                    (unsigned)(to_ms_since_boot(get_absolute_time()) - relogin_ms));
        }
        if (link == CYW43_LINK_UP && time_reached(next_dns_check)) {
            cyw43_arch_lwip_begin();
            apply_dns();
            cyw43_arch_lwip_end();
            next_dns_check = make_timeout_time_ms(1000);
        }
        bool no_keys = keys_lost();
        bool changed = watch.changed;
        if (link != CYW43_LINK_UP && !no_keys && !changed && chip_logs_in())
            break;
        if (link != CYW43_LINK_UP || no_keys || changed) {
            if (changed) {
                log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the network's security has changed, reconnecting");
                prefer_bssid = false;       // or start_join() keeps to that access point, and to how it was joined
            } else if (no_keys && relogin)
                log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: no keys at the new login, reconnecting");
            else if (no_keys)
                log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "wifi: the access point has started over and "
                        "sends no keys, reconnecting");
            else
                log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                        "wifi: link lost (status %d), reconnecting", link);
            keys_since = 0;
            relogin = false;
            // Not asked for (wifi_reconnect() leaves W_UP without coming here): a drop.
            down_since_s = uptime_s();
            drops++;
            drop_at_s[drop_next] = down_since_s;
            drop_next = (drop_next + 1) % WIFI_DROP_TIMES;
            if (drop_n < WIFI_DROP_TIMES)
                drop_n++;
            cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
            switch_tries = 0;
            begin_attempt();
            loop_wake(WAKE_NET);        // jobs that wait for the network see it's gone
        } else if (keepalive && time_reached(next_keepalive)) {
            cyw43_arch_lwip_begin();
            etharp_gratuitous(sta());
            cyw43_arch_lwip_end();
            next_keepalive = make_timeout_time_ms(KEEPALIVE_MS);
        }
        break;
    case W_WAIT:
        if (time_reached(deadline))
            begin_attempt();
        break;
    }
    poll_due();
}

bool wifi_key_stored(const config_wifi_net_t *net) {
    return wifi_psk_usable(owner_secret(), net);
}

void wifi_set_keepalive(bool on) {
    keepalive = on;
    next_keepalive = get_absolute_time();       // announce straight away when turned on
}

bool wifi_keepalive(void) {
    return keepalive;
}

void wifi_arp_counts(unsigned *received, unsigned *sent) {
    if (!board_radio_ok()) {        // the chip's driver didn't start (#546)
        *received = *sent = 0;
        return;
    }
    cyw43_arch_lwip_begin();
    *received = lwip_stats.etharp.recv;
    *sent = lwip_stats.etharp.xmit;
    cyw43_arch_lwip_end();
}

bool wifi_up(void) {
    return state == W_UP;
}

bool wifi_joined(void) {
    return state == W_UP || state == W_VERIFY;
}

ap_station_t wifi_station(void) {
    return (ap_station_t){
        .joined = state == W_UP,
        // The chip logging in again is a join too.
        .busy = state == W_SCANNING || state == W_CONNECTING || state == W_VERIFY ||
                (state == W_UP && relogin),
        .scanning = board_radio_ok() && cyw43_wifi_scan_active(&cyw43_state),
        .networks = state != W_OFF,
        .round_failed = failed_rounds != 0,
    };
}

bool wifi_subnet(uint32_t *address, uint8_t *prefix) {
    cyw43_arch_lwip_begin();
    bool there = route_out_subnet(sta(), address, prefix);
    cyw43_arch_lwip_end();
    return there;
}

bool wifi_network(void) {
    return wifi_up() || wifi_ap_up();
}

bool wifi_uses(const char *ssid) {
    bool on = state == W_CONNECTING || state == W_VERIFY || state == W_UP;
    return wifi_pick_uses(state == W_SCANNING || state == W_WAIT, on ? nets[cur].ssid : NULL, ssid);
}

void wifi_forget(const char *ssid) {
    cyw43_arch_lwip_begin();            // as take_networks()
    for (unsigned i = 0; i < net_count; i++)
        if (!strcmp(nets[i].ssid, ssid)) {
            wifi_psk_wipe(nets[i].password, sizeof(nets[i].password));
            wifi_psk_wipe(nets[i].psk, sizeof(nets[i].psk));
            wifi_psk_wipe(nets[i].psk_check, sizeof(nets[i].psk_check));
        }
    cyw43_arch_lwip_end();
}

const char *wifi_ssid(void) {
    return state == W_UP ? nets[cur].ssid : NULL;
}

const char *wifi_security(void) {
    return state != W_UP ? NULL : !nets[cur].password[0] ? "open"
         : join_how == WIFI_JOIN_WPA3 ? "WPA3" : "WPA2";
}

static bool net_bit(uint32_t bits, const char *ssid) {
    for (unsigned i = 0; i < net_count; i++)
        if (!strcmp(nets[i].ssid, ssid))
            return bits >> i & 1;
    return false;
}

bool wifi_wpa3_missing(const char *ssid) {
    return net_bit(wpa3_missing, ssid);
}

bool wifi_old_only(const char *ssid) {
    return net_bit(old_only, ssid);
}

const char *wifi_state(void) {
    switch (state) {
    case W_OFF:        return wifi_ap_alone() ? "off: the board runs its own network" : settings()->wifi[0].ssid[0] ? "stopped" : "not configured";
    case W_SCANNING:   return "scanning";
    case W_VERIFY:     return "connecting";
    case W_CONNECTING: return "connecting";
    case W_UP:         return "connected";
    case W_WAIT:       return "waiting to retry";
    }
    return "?";
}

void wifi_counts(wifi_counts_t *out) {
    *out = (wifi_counts_t){
        .configured = settings()->wifi[0].ssid[0] != '\0' && !wifi_ap_alone(),
        .running = state != W_OFF,
        .up = state == W_UP,
        .down_since_s = down_since_s,
        .drops = drops,
        .drop_n = drop_n,
        .join_rssi = join_rssi,
        .ver = chip_ver,
    };
    memcpy(out->drop_at_s, drop_at_s, sizeof(drop_at_s));
}

#ifdef SOS_TEST_COMMANDS
bool wifi_fault_drop(void) {
    if (state != W_UP)
        return false;
    // The chip answers with its DISASSOC event, on which the driver sets the link down and clears
    // its join state (cyw43_ctrl.c); wifi_poll()'s W_UP case then sees the link lost.
    sent_away = true;
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    return true;
}
#endif

bool wifi_radio(wifi_radio_t *r) {
    if (!board_radio_ok()) {        // the chip's driver didn't start (#546)
        memset(r, 0, sizeof(*r));
        return false;
    }
    memset(r, 0, sizeof(*r));
    if (state != W_UP)
        return false;
    uint32_t ch[3] = {0};           // channel_info_t: hardware, target, scan channel
    // Extras; left 0 if the chip doesn't answer.
    cyw43_ioctl(&cyw43_state, IOCTL_GET_RATE, sizeof(r->rate), (uint8_t *)&r->rate, CYW43_ITF_STA);
    cyw43_ioctl(&cyw43_state, IOCTL_GET_PHY_NOISE, sizeof(r->noise), (uint8_t *)&r->noise,
                CYW43_ITF_STA);
    uint8_t var[12] = "qtxpower";
    if (cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, sizeof(var), var, CYW43_ITF_STA) == 0) {
        memcpy(&r->txpower, var, 4);
        r->txpower &= 0xff;         // the top bit flags an override
    }
    return cyw43_wifi_get_rssi(&cyw43_state, &r->rssi) == 0 &&
           cyw43_wifi_get_bssid(&cyw43_state, r->bssid) == 0 &&
           cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_CHANNEL, sizeof(ch), (uint8_t *)ch,
                       CYW43_ITF_STA) == 0 &&
           ((r->channel = ch[0]), true);
}

unsigned wifi_chip_counters(uint32_t out[WIFI_CHIP_COUNTER_WORDS]) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return 0;
    const size_t bytes = WIFI_CHIP_COUNTER_WORDS * sizeof(uint32_t);
    memset(out, 0, bytes);
    strcpy((char *)out, "counters");            // the request goes in the buffer the answer uses
    if (cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, bytes, (uint8_t *)out, CYW43_ITF_STA) != 0)
        return 0;
    return WIFI_CHIP_COUNTER_WORDS;
}

int wifi_iovar_get(const char *name, uint32_t *value) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return -1;
    uint8_t buf[64] = {0};
    size_t n = strlen(name);
    if (n + 1 > sizeof(buf) - 4)
        return -1;
    memcpy(buf, name, n + 1);
    int r = cyw43_ioctl(&cyw43_state, CYW43_IOCTL_GET_VAR, sizeof(buf), buf, CYW43_ITF_STA);
    memcpy(value, buf, 4);
    return r;
}

int wifi_iovar_set(const char *name, uint32_t value) {
    if (!board_radio_ok())          // the chip's driver didn't start (#546)
        return -1;
    uint8_t buf[64] = {0};
    size_t n = strlen(name);
    if (n + 1 > sizeof(buf) - 4)
        return -1;
    memcpy(buf, name, n + 1);
    memcpy(buf + n + 1, &value, 4);
    return cyw43_ioctl(&cyw43_state, CYW43_IOCTL_SET_VAR, n + 1 + 4, buf, CYW43_ITF_STA);
}
