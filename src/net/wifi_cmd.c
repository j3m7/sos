// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `wifi` and `net` commands (moved from shell/shell.c, docs/design/build-features.md §4.1).

#include "net/dns_stats.h"
#include "net/route_out.h"
#include "net/wifi_cmd.h"
#include "core/board.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "lwip/dns.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/stats.h"

#include "core/config.h"
#include "core/countcheck.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/settings.h"
#include "net/wifi.h"
#include "net/wifi_ap.h"
#if SOS_HAVE_AP
#include "net/wifi_ap_cmd.h"
#endif
#include "net/wifi_psk.h"
#include "net/wifi_sec.h"
#include "net/wifistat.h"
#if SOS_HAVE_WIREGUARD
#include "net/wg_cmd.h"
#endif

// The Wi-Fi chip's driver didn't start at boot (#546): say so instead of touching it.
static bool no_radio(shell_t *sh, const char *what) {
    if (board_radio_ok())
        return false;
    shell_eprintf(sh, "%s: no network: the Wi-Fi chip didn't start at boot (see dmesg)\n", what);
    shell_job_failed(sh);
    return true;
}

static void cmd_net(shell_t *sh) {
    if (no_radio(sh, "net"))
        return;
    int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    const char *s = link == CYW43_LINK_UP ? "up" : link == CYW43_LINK_JOIN ? "joined"
                  : link == CYW43_LINK_NOIP ? "no ip" : link == CYW43_LINK_FAIL ? "failed"
                  : link == CYW43_LINK_NONET ? "no network" : link == CYW43_LINK_BADAUTH ? "bad auth"
                  : "down";
    int32_t rssi = 0;
    cyw43_wifi_get_rssi(&cyw43_state, &rssi);

    char ip[16], gw[16];
    const char *host;
    cyw43_arch_lwip_begin();
    struct netif *n = &cyw43_state.netif[CYW43_ITF_STA];
    ip4addr_ntoa_r(netif_ip4_addr(n), ip, sizeof(ip));
    ip4addr_ntoa_r(netif_ip4_gw(n), gw, sizeof(gw));
    host = netif_get_hostname(n);
    dns_counts_t dns;
    dns_stats_counts(&dns);                 // counted under the lock (net/resolve.c)
    unsigned by = route_out_default();
    bool no_way = by == FW_INTERFACES;
    // The resolvers in use (net/dns_servers.h).
    char servers[DNS_MAX_SERVERS * (IPADDR_STRLEN_MAX + 2)] = "";
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        const ip_addr_t *a = dns_getserver(i);
        if (!a || ip_addr_isany(a))
            continue;
        char one[IPADDR_STRLEN_MAX];
        ipaddr_ntoa_r(a, one, sizeof(one));
        size_t len = strlen(servers);
        snprintf(servers + len, sizeof(servers) - len, "%s%s", len ? ", " : "", one);
    }
    cyw43_arch_lwip_end();

    shell_printf(sh, "wifi:  %s, rssi %ld dBm\n", s, (long)rssi);
    // The address in use, and a change waiting for the next join (#610).
    bool active = wifi_static_ip_active(), want = wifi_static_ip();
    shell_printf(sh, "ip:    %s%s\n", ip,
                 active && want ? " (static)"
                 : active ? " (static; DHCP from the next 'wifi connect')"
                 : want ? " (dhcp; static from the next 'wifi connect')" : "");
    shell_printf(sh, "gw:    %s\n", gw);
    if (servers[0])
        shell_printf(sh, "dns:   %s (%s)\n", servers, by == FW_WG ? "in the tunnel"
                     : wifi_static_dns() ? "static"
                     : active ? "static address: the gateway" : "dhcp");
    else
        shell_printf(sh, "dns:   (none)%s\n", no_way ? ": there is no default route ('route')" : "");
    // lwIP's answer table since boot (#616): hits answered from it, misses that sent a query,
    // refused when it was full of queries in flight.
    shell_printf(sh, "       %lu hits, %lu misses, %lu refused\n", (unsigned long)dns.hits,
                 (unsigned long)dns.misses, (unsigned long)dns.refused);
    shell_printf(sh, "host:  %s\n", host ? host : "");
    uint8_t mac[CONFIG_MAC_LEN], own[CONFIG_MAC_LEN];
    char text[WIFI_MAC_TEXT];
    if (wifi_mac(mac, own))
        shell_printf(sh, "mac:   %s%s\n", wifi_mac_text(mac, text),
                     memcmp(mac, own, sizeof(mac)) ? " (set with 'wifi mac')" : "");
    unsigned arp_in, arp_out;
    wifi_arp_counts(&arp_in, &arp_out);
    shell_printf(sh, "arp:   %u received, %u sent; keepalive %s\n", arp_in, arp_out,
                 wifi_keepalive() ? "on" : "off (testing)");
#if SOS_HAVE_WIREGUARD
    wg_net_line(sh);
#endif
}

// --- static settings (#610) ----------------------------------------------------------------------

static void ipv4_text(char *out, size_t cap, const uint8_t b[4]) {
    snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static void applied_later(shell_t *sh) {
    shell_eprintf(sh, "takes effect at the next Wi-Fi connect ('wifi connect')\n");
}

// `net dns`: show; `net dns <addr> [<addr>]`: static resolvers; `net dns auto`: the lease's.
static void cmd_dns(shell_t *sh, char *args) {
    const sos_config_t *c = settings();
    char *a = strtok(args, " "), *b = a ? strtok(NULL, " ") : NULL;
    if (!a) {
        char one[16], two[16];
        ipv4_text(one, sizeof(one), c->dns_servers[0]);
        ipv4_text(two, sizeof(two), c->dns_servers[1]);
        if (!wifi_static_dns())
            shell_printf(sh, "dns: auto (the Wi-Fi network's DHCP lease)\n");
        else
            shell_printf(sh, "dns: %s%s%s (static)\n", one, c->dns_servers[1][0] ? ", " : "",
                         c->dns_servers[1][0] ? two : "");
        return;
    }
    if (!shell_require_root(sh))
        return;
    uint8_t want[CONFIG_DNS_SERVERS][4] = {{0}};
    if (!strcmp(a, "auto") && !b) {
        // nothing set: the lease's
    } else if (strtok(NULL, " ") || !config_parse_ipv4(a, want[0]) ||
               (b && !config_parse_ipv4(b, want[1]))) {
        shell_eprintf(sh, "usage: net dns <address> [<address>] | net dns auto\n");
        shell_job_misused(sh);
        return;
    }
    const char *why = config_check_dns_servers(want);
    if (why) {
        shell_eprintf(sh, "net dns: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    if (shell_change_failed(sh, settings_set_array(dns_servers, want)))
        return;
    shell_log_change(sh, "config: DNS servers set to %s%s%s", a,
                     b ? " " : "", b ? b : "");
    shell_eprintf(sh, "in use within a second while connected\n");
}

typedef struct { const uint8_t *addr, *gw; uint8_t prefix; } static_ip_t;

static const char *static_ip_change(sos_config_t *cfg, void *arg) {
    const static_ip_t *ip = arg;
    memcpy(cfg->ip_addr, ip->addr, 4);
    memcpy(cfg->ip_gateway, ip->gw, 4);
    cfg->ip_prefix = ip->prefix;
    return NULL;
}

// `net ip`: show; `net ip <addr>/<prefix> <gateway>`: a static address; `net ip auto`: DHCP.
static void cmd_ip(shell_t *sh, char *args) {
    const sos_config_t *c = settings();
    char *a = strtok(args, " "), *g = a ? strtok(NULL, " ") : NULL;
    if (!a) {
        char addr[16], gw[16];
        ipv4_text(addr, sizeof(addr), c->ip_addr);
        ipv4_text(gw, sizeof(gw), c->ip_gateway);
        if (!wifi_static_ip())
            shell_printf(sh, "ip: auto (DHCP)\n");
        else
            shell_printf(sh, "ip: %s/%u, gateway %s (static)\n", addr, c->ip_prefix, gw);
        return;
    }
    if (!shell_require_root(sh))
        return;
    uint8_t addr[4] = {0}, gw[4] = {0}, prefix = 0;
    if (!strcmp(a, "auto") && !g) {
        // DHCP
    } else {
        char *slash = strchr(a, '/');
        char *end = NULL;
        long p = slash ? strtol(slash + 1, &end, 10) : -1;
        if (slash)
            *slash = '\0';
        if (!slash || !g || strtok(NULL, " ") || !end || *end || p < 0 || p > 32 ||
            !config_parse_ipv4(a, addr) || !config_parse_ipv4(g, gw)) {
            shell_eprintf(sh, "usage: net ip <address>/<prefix> <gateway> | net ip auto\n");
            shell_job_misused(sh);
            return;
        }
        prefix = (uint8_t)p;
        if (!prefix) {
            shell_eprintf(sh, "net ip: the prefix length must be 8 to 30\n");
            shell_job_failed(sh);
            return;
        }
    }
    const char *why = config_check_static_ip(addr, prefix, gw);
    if (why) {
        shell_eprintf(sh, "net ip: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    static_ip_t ip = {addr, gw, prefix};
    if (shell_change_failed(sh, settings_change(static_ip_change, &ip)))
        return;
    if (prefix) {
        shell_log_change(sh, "config: static address %s/%u, gateway %s", a,
                         prefix, g);
        if (!wifi_static_dns())
            shell_eprintf(sh, "no DNS servers set ('net dns'): the gateway will be asked\n");
        shell_eprintf(sh, "a static address isn't registered with the router's DNS: the "
                          "board's name may stop resolving on the network\n");
    } else {
        shell_log_change(sh, "config: address from DHCP");
    }
    applied_later(sh);
}

void net_command(shell_t *sh, char *args) {
    while (args && *args == ' ')
        args++;
    if (!args || !*args) {
        cmd_net(sh);
    } else if (!strncmp(args, "dns", 3) && (args[3] == ' ' || !args[3])) {
        cmd_dns(sh, args + 3);
    } else if (!strncmp(args, "ip", 2) && (args[2] == ' ' || !args[2])) {
        cmd_ip(sh, args + 2);
    } else {
        shell_eprintf(sh, "usage: net | net dns [<address> [<address>] | auto] | "
                          "net ip [<address>/<prefix> <gateway> | auto]\n");
        shell_job_misused(sh);
    }
}

// --- Wi-Fi ---------------------------------------------------------------------------------------

static char pending_ssid[CONFIG_SSID_MAX + 1];

// The Wi-Fi settings and state, for `wifi` and `config`. "wifi password" says whether one is
// saved (never the password itself); the board has no login password, SSH is keys only.
void wifi_show(shell_t *sh) {
    const sos_config_t *c = settings();
    unsigned n = config_wifi_count(c);
    const char *now = wifi_ssid();
    if (!n)
        shell_printf(sh, "wifi network:  (not configured)\n");
    for (unsigned i = 0; i < n; i++) {
        config_wifi_net_t net;
        config_wifi_get(c, i, &net);
        shell_printf(sh, "wifi network %u: %s, %s%s%s\n", i + 1, net.ssid,
                     net.password[0] ? "password set" : "open network",
                     net.wpa3 ? ", WPA3 only" : wifi_key_stored(&net) ? ", key stored" : "",
                     now && !strcmp(now, net.ssid) ? " (connected)" : "");
        if (wifi_wpa3_missing(net.ssid))
            shell_printf(sh, "                not joined: it was joined with WPA3 before, and what answers to "
                         "its name now\n                offers less; if that is right, save it again ('man wifi')\n");
        if (wifi_old_only(net.ssid))
            shell_printf(sh, "                not joined: it offers only WPA or WEP, which isn't supported\n");
        wifi_psk_wipe(&net, sizeof(net));
    }
    const char *how = wifi_security();
    shell_printf(sh, "wifi state:    %s%s%s\n", wifi_state(), how ? ", " : "", how ? how : "");
    shell_printf(sh, "wifi power:    saving %s\n", c->wifi_powersave ? "on" : "off");
    shell_printf(sh, "wifi retries:  %u%s\n", config_wifi_retries(c),
                 c->wifi_retries ? "" : " (default)");
    shell_printf(sh, "wifi country:  %s\n", c->wifi_country[0] ? c->wifi_country : "worldwide");
}

static void stats_row(shell_t *sh, const char *name, const struct stats_proto *p) {
    shell_printf(sh, "  %-5s sent %-8u received %-8u dropped %u (checksum %u, length %u, memory %u, "
                     "protocol %u, other %u)\n", name, (unsigned)p->xmit, (unsigned)p->recv,
                 (unsigned)p->drop, (unsigned)p->chkerr, (unsigned)p->lenerr, (unsigned)p->memerr,
                 (unsigned)p->proterr, (unsigned)p->err);
}

// Radio state and packet counters, for chasing packet loss.

// Version 10's counters that tell where frames go missing (#750), by their names in
// wl_cnt_ver_ten_t, each with its index there (`c` starts after the version/length word).
static const struct {
    unsigned char index;
    const char *name;
} chip_v10[] = {
    {71, "rxdfrmucastmbss"}, {15, "rxframe"}, {110, "rxdup"}, {67, "rxbadfcs"}, {68, "rxbadplcp"},
    {69, "rxcrsglitch"}, {70, "rxstrt"},
    {19, "rxnobuf"}, {31, "rxoflo"}, {90, "rxf0ovfl"}, {41, "dmade"},
    {0, "txframe"}, {2, "txretrans"}, {107, "txfail"}, {49, "txrtsfrm"}, {112, "txnocts"},
    {88, "rxrsptmout"}, {85, "rxbeaconmbss"}, {87, "rxbeaconobss"},
};

static void chip_named(shell_t *sh, const uint32_t *c) {
    static const char *const groups[] = {"receive", "dropped in the chip", "transmit",
                                         "beacons"};
    static const unsigned char ends[] = {7, 11, 17, 19};  // chip_v10[] index ending each group
    shell_printf(sh, "chip counters by name (wl_cnt version 10):\n");
    unsigned k = 0;
    for (unsigned g = 0; g < 4; g++) {
        char line[200];
        int n = snprintf(line, sizeof(line), "  %s:", groups[g]);
        for (; k < ends[g] && n > 0 && (size_t)n < sizeof(line); k++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u", chip_v10[k].name,
                          (unsigned)c[chip_v10[k].index]);
        shell_printf(sh, "%s\n", line);
    }
}
static void wifi_stats(shell_t *sh, bool chip) {
    if (no_radio(sh, "wifi stats"))
        return;
    wifi_radio_t r;
    if (wifi_radio(&r))
        shell_printf(sh, "radio:  signal %d dBm, channel %u, access point "
                         "%02x:%02x:%02x:%02x:%02x:%02x\n", (int)r.rssi, (unsigned)r.channel,
                     r.bssid[0], r.bssid[1], r.bssid[2], r.bssid[3], r.bssid[4], r.bssid[5]);
    else
        shell_printf(sh, "radio:  not connected\n");
    if (r.channel)
        shell_printf(sh, "        noise %d dBm, transmit rate %d.%d Mbit/s, transmit power limit %s"
                         "%d.%02d dBm\n", (int)r.noise, (int)(r.rate / 2), (int)(r.rate % 2) * 5,
                     r.txpower == 127 ? "not set: " : "", (int)(r.txpower / 4),
                     (int)(r.txpower % 4) * 25);
    struct stats_ st;
    cyw43_arch_lwip_begin();
    st = lwip_stats;
    struct stats_mem pool = *lwip_stats.memp[MEMP_PBUF_POOL], seg = *lwip_stats.memp[MEMP_TCP_SEG],
                     pcb = *lwip_stats.memp[MEMP_TCP_PCB];
    cyw43_arch_lwip_end();
    shell_printf(sh, "packets since boot:\n");
    stats_row(sh, "arp", &st.etharp);
    stats_row(sh, "ip", &st.ip);
    stats_row(sh, "icmp", &st.icmp);
    stats_row(sh, "udp", &st.udp);
    stats_row(sh, "tcp", &st.tcp);
    shell_printf(sh, "tcp:    %u segments resent, %u connections reset or failed\n",
                 (unsigned)st.mib2.tcpretranssegs,
                 (unsigned)(st.mib2.tcpattemptfails + st.mib2.tcpestabresets));
    shell_printf(sh, "pools:  packets %u/%u in use (most %u, %u failures); segments most %u/%u "
                     "(%u failures); connections most %u/%u (%u failures); heap most %u/%u "
                     "(%u failures)\n",
                 (unsigned)pool.used, (unsigned)pool.avail, (unsigned)pool.max, (unsigned)pool.err,
                 (unsigned)seg.max, (unsigned)seg.avail, (unsigned)seg.err, (unsigned)pcb.max,
                 (unsigned)pcb.avail, (unsigned)pcb.err, (unsigned)st.mem.max,
                 (unsigned)st.mem.avail, (unsigned)st.mem.err);
    // The driver's errors and the link's drops (docs/design/health.md §9.9: the `wifi` check).
    wifistat_t ws;
    wifistat_get(&ws);
    wifi_counts_t wc;
    wifi_counts(&wc);
    char fw[16];
    countcheck_fw_version(wc.ver, fw, sizeof(fw));
    shell_printf(sh, "driver: %u timeouts, %u bus, %u io, %u tx, %u other since boot; %u link "
                     "drops; firmware %s\n", (unsigned)ws.timeout, (unsigned)ws.bus,
                 (unsigned)ws.io, (unsigned)ws.tx, (unsigned)ws.other, (unsigned)wc.drops,
                 fw[0] ? fw : "unknown");
    if (!chip)
        return;
    // The chip's counters come as a version/length word and 32-bit values, laid out by version.
    // This firmware (7.95.49) answers version 10: wl_cnt_ver_ten_t in Infineon's whd_wlioctl.h
    // (NFIFO 6), index 0 being the first counter after the version/length word (#750). For it the
    // counters that say where frames go missing are named first; all are then shown raw (compare
    // two readings: they count since the chip started). tools/board/echo-latency.py names the
    // rest. The buffer the chip answers into (1 KB), for this command only; the first 128 words
    // are shown.
    uint32_t *c = heap_alloc(HEAP_NET, WIFI_CHIP_COUNTER_WORDS * sizeof(uint32_t));
    unsigned n = c ? wifi_chip_counters(c) : 0;
    if (n > 128)
        n = 128;
    if (!n) {
        shell_eprintf(sh, "chip counters: %s\n", c ? "not available" : "out of memory");
        shell_job_failed(sh);
        heap_release(HEAP_NET, c);
        return;
    }
    unsigned version = c[0] & 0xffff, bytes = c[0] >> 16;
    // Named only when the reply reaches the last named counter (index 112, word 113): a shorter
    // one would show words the chip didn't write as counters.
    if (version == 10 && bytes / 4 > 113 && bytes <= WIFI_CHIP_COUNTER_WORDS * 4)
        chip_named(sh, c + 1);
    shell_printf(sh, "chip counters (version %u, %u bytes), index: value, zeros omitted:\n",
                 version, bytes);
    for (unsigned i = 1, col = 0; i < n; i++)
        if (c[i])
            shell_printf(sh, "%3u: %-10u%s", i - 1, (unsigned)c[i], ++col % 5 ? " " : "\n");
    shell_printf(sh, "\n");
    heap_release(HEAP_NET, c);
}

static const char *add_change(sos_config_t *cfg, void *password) {
    return config_wifi_add(cfg, pending_ssid, password);
}

static const char *set_change(sos_config_t *cfg, void *password) {
    return config_wifi_set_first(cfg, pending_ssid, password);
}

// `wifi set` (arg NULL) replaces the first network; `wifi add` (arg non-NULL) adds one after
// the others.
static void on_wifi_password(shell_t *sh, char *answer, void *arg) {
    if (!answer)
        return;
    bool add = arg != NULL;
    const char *err = settings_change(add ? add_change : set_change, answer);
    memset(answer, 0, strlen(answer));
    if (shell_change_failed(sh, err))
        return;
    if (add) {
        shell_log_change(sh, "config: Wi-Fi network '%s' added", pending_ssid);
        if (!wifi_up())
            wifi_reconnect();       // it may be the one in reach
    } else {
        shell_log_change(sh, "config: Wi-Fi network set to '%s'", pending_ssid);
        wifi_reconnect();
    }
}

// Tab at an SSID question: the networks a scan hears (net/wifi.c), strongest first, each with
// its signal in the list.
typedef struct {
    shell_value_fn fn;
    void *arg;
} ssid_tab_t;

static void ssid_one(const char *ssid, int rssi, void *arg) {
    ssid_tab_t *t = arg;
    char note[16];
    snprintf(note, sizeof(note), "%d dBm", rssi);
    t->fn(ssid, note, t->arg);
}

static bool tab_ssids(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    ssid_tab_t t = {fn, arg};
    return wifi_names_each(ssid_one, &t);
}

// Ask for an SSID, with Tab offering the networks around: a scan starts now (about 0.5 s). The
// answer's callback calls wifi_names_stop().
void wifi_ask_ssid(shell_t *sh, const char *prompt, shell_answer_fn fn, void *arg) {
    shell_ask(sh, prompt, false, fn, arg);
    wifi_names_start();
    shell_ask_complete(sh, tab_ssids);
}

static void on_wifi_ssid(shell_t *sh, char *answer, void *arg) {
    wifi_names_stop();
    if (!answer)
        return;
    const char *err = config_check_ssid(answer);
    if (!err && arg && config_wifi_find(settings(), answer) >= 0)
        err = "that network is already saved (remove it first to change its password)";
    if (!err && arg && config_wifi_count(settings()) == CONFIG_WIFI_NETS)
        err = "the network list is full (5 networks)";
    if (err) {
        shell_eprintf(sh, "not changed: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    strcpy(pending_ssid, answer);
    shell_ask(sh, "Password (empty for an open network): ", true, on_wifi_password, arg);
}

// `wifi remove <n>` and `wifi prefer <n>`: n as `wifi` numbers them. Returns the index, or -1
// after saying why not.
static int wifi_number(shell_t *sh, const char *arg) {
    char *end;
    long n = strtol(arg, &end, 10);
    if (*arg == '\0' || *end != '\0' || n < 1 || n > (long)config_wifi_count(settings())) {
        shell_eprintf(sh, "no network %s ('wifi' lists them)\n", arg);
        shell_job_failed(sh);
        return -1;
    }
    return (int)n - 1;
}

// The network being set or added is kept between its two questions, the SSID and the password,
// in pending_ssid: one asker at a time (users.md §8.1), or a second `wifi set` or `wifi add`
// would give the first's password to its own network.
static bool ssid_question_taken(shell_t *sh, const char *cmd) {
    static const shell_answer_fn steps[] = {on_wifi_ssid, on_wifi_password};
    return shell_question_taken(sh, cmd, SHELL_QUESTIONS(steps));
}

static const char *remove_change(sos_config_t *cfg, void *number) {
    config_wifi_remove(cfg, *(const unsigned *)number);
    return NULL;
}

static const char *prefer_change(sos_config_t *cfg, void *number) {
    config_wifi_prefer(cfg, *(const unsigned *)number);
    return NULL;
}

#define SCAN_POLL_US 50000              // how often `wifi scan` asks whether the chip is done

// `wifi scan`: the access points around, one a line, strongest first. Any user: the names are
// what every device near hears, `wifi` shows the one connected to, and a script may scan too
// (sos.wifi.scan()).
static bool scan_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {                       // Ctrl-C, or the session ended
        wifi_scan_stop();
        return false;
    }
    switch (wifi_scan_step()) {
    case WIFI_SCAN_RUNNING:
        shell_job_wait_until(sh, time_us_64() + SCAN_POLL_US);
        return true;
    case WIFI_SCAN_FAILED:
        shell_eprintf(sh, "wifi scan: the scan didn't start or didn't end\n");
        shell_job_failed(sh);
        wifi_scan_stop();
        return false;
    case WIFI_SCAN_DONE:
        break;
    }
    unsigned count;
    bool full;
    const wifi_station_t *s = wifi_scan_results(&count, &full);
    wifi_radio_t r;
    bool up = wifi_radio(&r);
    unsigned on_channel[15] = {0};      // 2.4 GHz: channels 1 to 14
    if (count)
        shell_printf(sh, "  channel  signal    access point       security   network\n");
    for (unsigned i = 0; i < count; i++) {
        char name[WIFI_NAME_LEN_MAX + 1];
        wifi_station_name(&s[i], name);
        bool hidden = wifi_station_hidden(&s[i]);
        char channel[12];               // "13+9": 40 MHz wide, on 13 and using 9 too
        if (s[i].second)
            snprintf(channel, sizeof(channel), "%u+%u", (unsigned)s[i].channel,
                     (unsigned)s[i].second);
        else
            snprintf(channel, sizeof(channel), "%u", (unsigned)s[i].channel);
        shell_printf(sh, "%c %7s  %4d dBm  %02x:%02x:%02x:%02x:%02x:%02x  %-9s  %s%s\n",
                     up && !memcmp(r.bssid, s[i].bssid, 6) ? '*' : ' ', channel,
                     (int)s[i].rssi, s[i].bssid[0], s[i].bssid[1], s[i].bssid[2], s[i].bssid[3],
                     s[i].bssid[4], s[i].bssid[5], wifi_sec_name(s[i].offers), hidden ? "(hidden)" : name,
                     s[i].offers == WIFI_SEC_OLD ? "  (not supported)" : "");
        if (s[i].channel < 15)
            on_channel[s[i].channel]++;
    }
    if (!count) {
        shell_printf(sh, "no access point heard\n");
    } else {
        char line[160];                 // 14 channels of "nn: nn, " at most
        int n = 0;
        for (unsigned c = 1; c < 15 && (size_t)n < sizeof(line); c++)
            if (on_channel[c])
                n += snprintf(line + n, sizeof(line) - (size_t)n, "%s%u: %u", n ? ", " : "", c,
                              on_channel[c]);
        shell_printf(sh, "%u access point%s%s; by channel %s\n", count, count == 1 ? "" : "s",
                     full ? ", the strongest (more were heard)" : "", line);
        if (up)
            shell_printf(sh, "* the one connected to\n");
    }
    wifi_scan_stop();
    return false;
}

static const uint8_t no_mac[CONFIG_MAC_LEN];

// `wifi mac`: the address in use, the chip's own, and a change that waits for a restart.
static void mac_show(shell_t *sh) {
    uint8_t used[CONFIG_MAC_LEN], own[CONFIG_MAC_LEN];
    char text[WIFI_MAC_TEXT];
    const uint8_t *set = settings()->wifi_mac;
    bool is_set = memcmp(set, no_mac, sizeof(no_mac)) != 0;
    if (!wifi_mac(used, own)) {
        shell_printf(sh, "in use:       not known: the Wi-Fi chip didn't say (see dmesg)\n");
        if (is_set)
            shell_printf(sh, "set:          %s\n", wifi_mac_text(set, text));
        return;
    }
    shell_printf(sh, "in use:       %s\n", wifi_mac_text(used, text));
    shell_printf(sh, "chip's own:   %s\n", wifi_mac_text(own, text));
    const uint8_t *next = is_set ? set : own;
    if (memcmp(next, used, sizeof(used)))
        shell_printf(sh, "next restart: %s\n", wifi_mac_text(next, text));
}

// `wifi mac <address>|default`: saved, and used from the next restart on.
static void mac_set(shell_t *sh, const char *word) {
    uint8_t mac[CONFIG_MAC_LEN] = {0};
    char text[WIFI_MAC_TEXT];
    if (strcmp(word, "default")) {
        const char *err = config_parse_mac(word, mac) ? config_check_mac(mac)
                          : "give the address as 02:00:5e:10:20:30, or 'default' for the chip's own";
        if (err) {
            shell_eprintf(sh, "not changed: %s\n", err);
            shell_job_failed(sh);
            return;
        }
    }
    if (shell_change_failed(sh, settings_set_array(wifi_mac, mac)))
        return;
    bool is_set = memcmp(mac, no_mac, sizeof(mac)) != 0;
    shell_log_change(sh, "config: wifi mac %s", is_set ? wifi_mac_text(mac, text) : "default");
    shell_eprintf(sh, "takes effect at the next boot ('reboot'); the network may then give the board "
                  "another IP address\n");
}

void wifi_command(shell_t *sh, char *args) {
    if (!args || !*args) {
        wifi_show(sh);
#if SOS_HAVE_AP
    } else if (!strncmp(args, "ap", 2) && (args[2] == ' ' || !args[2])) {
        wifi_ap_command(sh, args + 2);
#endif
    } else if (!strcmp(args, "scan")) {
        const char *why = wifi_scan_start();
        if (why) {
            shell_eprintf(sh, "wifi scan: %s\n", why);
            shell_job_failed(sh);
            return;
        }
        shell_run_job(sh, scan_step, NULL);
    } else if (!strcmp(args, "set")) {
        if (shell_require_root(sh) && !ssid_question_taken(sh, "wifi set"))
            wifi_ask_ssid(sh, "SSID: ", on_wifi_ssid, NULL);
    } else if (!strcmp(args, "add")) {
        if (shell_require_root(sh) && !ssid_question_taken(sh, "wifi add"))
            wifi_ask_ssid(sh, "SSID: ", on_wifi_ssid, (void *)1);
    } else if (!strncmp(args, "remove ", 7)) {
        int i;
        if (!shell_require_root(sh) || (i = wifi_number(sh, args + 7)) < 0)
            return;
        config_wifi_net_t net;
        config_wifi_get(settings(), (unsigned)i, &net);
        bool used = wifi_uses(net.ssid);    // joined, or on the way there
        if (shell_change_failed(sh, settings_change(remove_change, &(unsigned){(unsigned)i}))) {
            wifi_psk_wipe(&net, sizeof(net));
            return;
        }
        shell_log_change(sh, "config: Wi-Fi network '%s' removed", net.ssid);
        if (!used && board_radio_ok())
            wifi_forget(net.ssid);
        wifi_psk_wipe(&net, sizeof(net));
        if (!config_wifi_count(settings()))
            shell_eprintf(sh, "warning: no Wi-Fi network left\n");
        if (used)
            wifi_reconnect();
    } else if (!strncmp(args, "prefer ", 7)) {
        int i;
        if (!shell_require_root(sh) || (i = wifi_number(sh, args + 7)) < 0)
            return;
        if (shell_change_failed(sh, settings_change(prefer_change, &(unsigned){(unsigned)i})))
            return;
        shell_log_change(sh,
                         "config: Wi-Fi network '%s' preferred", settings()->wifi[0].ssid);
        if (wifi_up() && strcmp(wifi_ssid(), settings()->wifi[0].ssid))
            shell_eprintf(sh, "takes effect on the next Wi-Fi connect ('wifi connect')\n");
    } else if (!strcmp(args, "connect")) {
        if (shell_require_root(sh) && wifi_ap_alone()) {
            shell_eprintf(sh, "wifi connect: the board runs its own network ('wifi ap off' ends it)\n");
            shell_job_failed(sh);
        } else if (shell_is_root(sh)) {
            shell_log_change(sh, "wifi: connect asked (the link is dropped and made again)");
            for (unsigned i = 0; i < config_wifi_count(settings()); i++) {
                config_wifi_net_t net;
                config_wifi_get(settings(), i, &net);
                if (wifi_old_only(net.ssid))
                    shell_eprintf(sh, "wifi connect: '%s' offered only WPA or WEP, which isn't supported: not joined "
                                  "unless that has changed\n", net.ssid);
                wifi_psk_wipe(&net, sizeof(net));
            }
            wifi_reconnect();
        }
    } else if (!strcmp(args, "keepalive on") || !strcmp(args, "keepalive off")) {
        // For testing only, so not saved: it's back on after a reboot.
        if (!shell_require_root(sh))
            return;
        wifi_set_keepalive(!strcmp(args, "keepalive on"));
        shell_log_change(sh,
                         "wifi: keepalive %s (until reboot)", wifi_keepalive() ? "on" : "off");
    } else if (!strcmp(args, "stats") || !strcmp(args, "stats chip")) {
        wifi_stats(sh, args[5] != 0);
#ifdef SOS_TEST_COMMANDS
    } else if (!strcmp(args, "fault drop")) {
        // Test builds (docs/design/health.md §9.9): a link drop nobody asked for, as the `wifi`
        // check counts one; wifi.c sees the link go and reconnects.
        if (!shell_require_root(sh))
            return;
        if (wifi_fault_drop()) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "wifi: fault: link dropped (test command)");
            shell_eprintf(sh, "dropped: wifi reconnects as after a real drop\n");
        } else {
            shell_eprintf(sh, "not connected\n");
            shell_job_failed(sh);
        }
#endif
    } else if (!strncmp(args, "iovar ", 6)) {
        // Debugging only: `wifi iovar <name> [value]` reads or writes a chip variable.
        if (!shell_require_root(sh))
            return;
        char *name = args + 6, *val = strchr(name, ' ');
        if (val)
            *val++ = '\0';
        uint32_t v = val ? (uint32_t)strtoul(val, NULL, 0) : 0;
        if (val)                            // a read changes nothing; a write goes to the chip
            shell_log_change(sh, "wifi: iovar %.40s set to %s", name, val);
        int r = val ? wifi_iovar_set(name, v) : wifi_iovar_get(name, &v);
        shell_printf(sh, "%s %s: result %d, value %u (0x%x)\n", val ? "set" : "get", name, r,
                     (unsigned)v, (unsigned)v);
    } else if (!strncmp(args, "country ", 8)) {
        if (!shell_require_root(sh))
            return;
        const char *v = !strcmp(args + 8, "worldwide") ? "" : args + 8;
        const char *err = config_check_country(v);
        if (err) {
            shell_eprintf(sh, "not changed: %s\n", err);
            shell_job_failed(sh);
            return;
        }
        char country[sizeof(settings()->wifi_country)] = {0};
        snprintf(country, sizeof(country), "%s", v);
        if (shell_change_failed(sh, settings_set_array(wifi_country, country)))
            return;
        shell_log_change(sh, "config: wifi country %s", v[0] ? v : "worldwide");
        shell_eprintf(sh, "takes effect at the next boot ('reboot')\n");
    } else if (!strcmp(args, "power")) {
        shell_printf(sh, "power saving: %s\n", settings()->wifi_powersave ? "on" : "off");
    } else if (!strcmp(args, "power on") || !strcmp(args, "power off")) {
        if (!shell_require_root(sh))
            return;
        if (shell_change_failed(sh, settings_set(wifi_powersave, !strcmp(args, "power on"))))
            return;
        wifi_apply_power();
        shell_log_change(sh,
                         "config: wifi power saving %s", settings()->wifi_powersave ? "on" : "off");
    } else if (!strcmp(args, "mac")) {
        mac_show(sh);
    } else if (!strncmp(args, "mac ", 4)) {
        if (shell_require_root(sh))
            mac_set(sh, args + 4);
    } else if (!strcmp(args, "retries")) {
        shell_printf(sh, "tries of a frame: %u%s\n", config_wifi_retries(settings()),
                     settings()->wifi_retries ? "" : " (default)");
    } else if (!strncmp(args, "retries ", 8)) {
        if (!shell_require_root(sh))
            return;
        uint8_t tries;
        if (!config_parse_wifi_retries(args + 8, &tries)) {
            shell_eprintf(sh, "not changed: %u to %u tries, or 'default' (%u)\n",
                          CONFIG_WIFI_RETRIES_MIN, CONFIG_WIFI_RETRIES_MAX,
                          CONFIG_WIFI_RETRIES_DEFAULT);
            shell_job_failed(sh);
            return;
        }
        if (shell_change_failed(sh, settings_set(wifi_retries, tries)))
            return;
        shell_log_change(sh, "config: wifi retries %u%s", config_wifi_retries(settings()),
                         tries ? "" : " (default)");
        if (!wifi_apply_retries()) {
            shell_eprintf(sh, "saved, but the Wi-Fi chip didn't take it (see dmesg)\n");
            shell_job_failed(sh);
        }
    } else {
        shell_eprintf(sh, "usage: wifi [set|add|remove <n>|prefer <n>|connect|scan|stats [chip]|power [on|off]|\n");
        shell_eprintf(sh, "            retries [<n>|default]|mac [<address>|default]|country <XX>|worldwide|\n");
        shell_eprintf(sh, "            keepalive on|off|iovar <name> [<value>]]\n");
        shell_job_misused(sh);
    }
}

// `wifi remove|prefer <n>`: the saved networks' numbers, as `wifi` shows them, with their SSIDs.
static void tab_wifi_numbers(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    char n[4];
    config_wifi_net_t net;
    for (unsigned i = 0; config_wifi_get(settings(), i, &net); i++) {
        snprintf(n, sizeof(n), "%u", i + 1);
        fn(n, net.ssid, arg);
    }
    wifi_psk_wipe(&net, sizeof(net));   // the copies hold the passphrase and the key
}

static const shell_values_t wifi_numbers = SHELL_VALUES_INIT(tab_wifi_numbers);

// The words Tab offers (shell.h).
#define END {0}
#define W(name) {name, NULL, 0}
static const shell_word_t on_off[] = {W("on"), W("off"), END};
static const shell_word_t on_off_admin[] = {
    {"on", NULL, SHELL_ROOT}, {"off", NULL, SHELL_ROOT}, END};
const shell_word_t wifi_words[] = {
    W("scan"),
#if SOS_HAVE_AP
    {"ap", wifi_ap_words, 0},
#endif
    {"stats", (const shell_word_t[]){W("chip"), END}, 0},
    {"set", NULL, SHELL_ROOT | SHELL_SAVES},
    {"add", NULL, SHELL_ROOT | SHELL_SAVES},
    {"remove", SHELL_VALUES_OF(wifi_numbers), SHELL_ROOT},
    {"prefer", SHELL_VALUES_OF(wifi_numbers), SHELL_ROOT},
    {"connect", NULL, SHELL_ROOT},
    {"power", on_off_admin, 0},             // shows the setting anywhere; on|off: console
    {"retries", (const shell_word_t[]){{"default", NULL, SHELL_ROOT}, END}, 0},     // as power
    {"mac", (const shell_word_t[]){{"default", NULL, SHELL_ROOT}, END}, 0},         // as power
    {"country", (const shell_word_t[]){W("worldwide"), END}, SHELL_ROOT},
    {"keepalive", on_off, SHELL_ROOT},
    {"iovar", NULL, SHELL_ROOT},
#ifdef SOS_TEST_COMMANDS
    {"fault", (const shell_word_t[]){W("drop"), END}, SHELL_ROOT | SHELL_HIDDEN},
#endif
    END};
#undef W
#undef END
