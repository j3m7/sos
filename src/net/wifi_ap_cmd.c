// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wifi_ap_cmd.h"

#include <stdio.h>
#include <string.h>

#include "core/health.h"
#include "core/random.h"
#include "core/settings.h"
#include "net/ap_conf.h"
#include "net/fw_cmd.h"
#include "net/prefix.h"
#include "net/wifi.h"
#include "net/wifi_ap.h"
#include "net/wifi_psk.h"

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "wifi ap: %s\n", why);
    shell_job_failed(sh);
}

static void own_name(char out[AP_NAME_MAX + 1]) {
    ap_conf_name(settings_network(), settings()->hostname, out);
}

static void address_text(uint32_t a, uint8_t prefix, char *out, size_t cap) {
    char ip[PREFIX_TEXT];
    prefix_text(a, 32, ip);
    snprintf(out, cap, "%s/%u", ip, prefix);
}

static bool unread(shell_t *sh) {
    const char *why = settings_unread(SETREC_NETWORK);
    if (why)
        failed(sh, why);
    return why != NULL;
}

static void show(shell_t *sh) {
    if (unread(sh))
        return;
    char name[AP_NAME_MAX + 1], address[PREFIX_TEXT + 4];
    wifi_ap_status_t s;
    wifi_ap_status(&s);
    own_name(name);
    uint32_t a;
    uint8_t prefix;
    const char *taken = wifi_ap_place(&a, &prefix);
    address_text(a, prefix, address, sizeof(address));
    unsigned channel = ap_conf_channel(settings_network(), settings()->wifi_country);
    // Up: what is on the air, and beside it what was set since.
    bool new_name = s.up && strcmp(s.name, name);
    bool new_channel = s.up && (channel ? s.channel != channel : !s.channel_auto);
    bool new_address = s.up && (s.address != a || s.prefix != prefix);
    shell_printf(sh, "state:     %s\n", !wifi_ap_on() || s.up ? s.state : "not up yet");
    if (wifi_ap_on() && !s.up)
        shell_printf(sh, "           %s\n", s.state);
    shell_printf(sh, "name:      %s\n", s.up ? s.name : name);
    if (new_name)
        shell_printf(sh, "           %s from the next start on\n", name);
    unsigned security = ap_conf_security(settings_network());
    const char *kind = ap_conf_security_name(s.up ? s.security : security);
    shell_printf(sh, "security:  %s, %s\n", kind ? kind : "not known to this firmware", settings_network()->ap_password[0]
                     ? s.up && s.old_key ? wifi_ap_needs_restart() ? "a new passphrase after 'reboot'"
                                                    : "a new passphrase from the next start on" : "passphrase set" : "a passphrase is made by 'wifi ap on'");
    if (s.up && s.security != security && ap_conf_security_name(security))
        shell_printf(sh, wifi_ap_needs_restart() ? "           %s after 'reboot'\n"
                         : "           %s from the next start on\n", ap_conf_security_name(security));
    if (s.up || channel)
        shell_printf(sh, "channel:   %u%s\n", s.up ? s.channel : channel, s.channel_joined ? ", the joined network's"
                         : s.channel_auto ? ", chosen automatically" : "");
    else
        shell_printf(sh, "channel:   chosen automatically at the start\n");
    bool join = settings_network()->ap_join, joins = wifi_ap_on() ? !wifi_ap_alone() : join;
    if (new_channel && !s.channel_joined) {
        const char *when = join ? ", with no network joined" : "";
        if (channel)
            shell_printf(sh, "           %u from the next start on%s\n", channel, when);
        else
            shell_printf(sh, join ? "           chosen automatically at a start with no network joined\n"
                             : "           chosen automatically from the next start on\n");
    }
    char now[PREFIX_TEXT + 4];
    address_text(s.address, s.prefix, now, sizeof(now));
    shell_printf(sh, "address:   %s\n", s.up ? now : address);
    if (s.up && taken)
        shell_printf(sh, "           it won't start again: %s\n", taken);
    else if (new_address)
        shell_printf(sh, "           %s from the next start on\n", address);
    const char *domain = ap_conf_domain(settings_network());
    shell_printf(sh, "domain:    %s\n", s.up ? s.domain : domain);
    if (s.up && strcmp(s.domain, domain))
        shell_printf(sh, "           %s from the next start on\n", domain);
    shell_printf(sh, "join:      %s\n", !joins ? "off, the board joins no other network"
                     : wifi_up() ? "on, and the board has joined one" : "on");
    if (joins != join)
        shell_printf(sh, "           %s from the next start on\n", join ? "on" : "off");
    bool forward = ap_conf_forward(settings_network()), will = SOS_HAVE_FORWARD && forward && join;
    shell_printf(sh, "forward:   %s\n", s.up ? !s.forwards ? "off" : wifi_up() ? "on, clients reach the joined network"
                                               : "on, once the board has joined a network"
                     : !forward ? "off" : !SOS_HAVE_FORWARD ? "on, but this firmware can't"
                     : join ? "on" : "on, but not without 'join on'");
    if (s.up && s.forwards != will)
        shell_printf(sh, "           %s from the next start on\n", will ? "on" : "off");
    else if (s.up && forward && !will)
        shell_printf(sh, "           it is set, but %s\n", SOS_HAVE_FORWARD ? "'join' is off" : "this firmware can't");
    if (!s.up)
        return;
    uint8_t mac[WIFI_AP_CLIENTS_MAX][6];
    unsigned n = wifi_ap_clients(mac);
    shell_printf(sh, "clients:   %u of at most %u\n", n, s.max_clients);
    for (unsigned i = 0; i < n; i++) {
        dhcpd_lease_t l;
        char ip[PREFIX_TEXT] = "";
        bool has = wifi_ap_lease(mac[i], &l);
        if (has)
            prefix_text(l.address, 32, ip);
        shell_printf(sh, "           %02x:%02x:%02x:%02x:%02x:%02x  %s%s%s\n", mac[i][0], mac[i][1],
                     mac[i][2], mac[i][3], mac[i][4], mac[i][5], has ? ip : "no address from the board",
                     has && l.name[0] ? "  " : "", has ? l.name : "");
    }
}

// --- on and off ----------------------------------------------------------------------------------

typedef struct {
    const fw_set_t *rules;                  // NULL: as they are
    int on;                                 // -1: as it is
    char password[AP_PASSWORD_LEN + 1];     // "": as it is
} save_t;
static save_t to_save;                      // for fw_change(), whose save has no argument

static const char *put(settings_network_t *net, void *arg) {
    const save_t *s = arg;
    if (s->rules)
        fw_live_put(s->rules, net);
    if (s->on >= 0)
        net->ap_on = (uint8_t)s->on;
    if (s->password[0]) {
        memset(net->ap_password, 0, sizeof(net->ap_password));
        memcpy(net->ap_password, s->password, sizeof(s->password));
    }
    return NULL;
}

// The rules and the rest in one record: never one without the other.
static const char *save_all(const fw_set_t *rules) {
    to_save.rules = rules;
    return settings_network_change(put, &to_save);
}

static bool new_password(shell_t *sh, char out[AP_PASSWORD_LEN + 1]) {
    const char *check = health_keys_ready(HEALTH_GATE_KEYS);
    if (check) {
        shell_eprintf(sh, "wifi ap: health check %s failed: no passphrase is made (see 'health')\n", check);
        shell_job_failed(sh);
        return false;
    }
    uint8_t random[AP_PASSWORD_LEN];
    if (!random_bytes(NULL, random, sizeof(random))) {
        failed(sh, "making a passphrase failed (random numbers)");
        return false;
    }
    ap_conf_password(random, out);
    wifi_psk_wipe(random, sizeof(random));
    return true;
}

static void show_key(shell_t *sh) {
    char name[AP_NAME_MAX + 1];
    own_name(name);
    shell_printf(sh, "network:     %s\npassphrase:  %s\n", name, settings_network()->ap_password);
    wifi_ap_status_t s;
    wifi_ap_status(&s);
    if (s.up && (s.old_key || strcmp(s.name, name)))
        shell_eprintf(sh, "note: the network that is up now still has the ones from before\n");
}

static void turn_on(shell_t *sh) {
    if (settings_network()->ap_on) {
        failed(sh, "it is on already: 'wifi ap' shows it");
        return;
    }
    fw_set_t s = *fw_live();
    if (!ap_conf_rules(&s)) {
        failed(sh, "no room for its rules ('allow ssh', 'dns' and 'dhcp on ap'): 16 at most, see 'fw'");
        return;
    }
    memset(&to_save, 0, sizeof(to_save));
    to_save.on = 1;
    bool ok = settings_network()->ap_password[0] || new_password(sh, to_save.password);
    ok = ok && fw_change(sh, &s, "ssh, dns and dhcp are let in on ap", save_all);
    wifi_psk_wipe(&to_save, sizeof(to_save));
    if (!ok)
        return;
    shell_log_change(sh, "wifi ap: on");
    show_key(sh);
    for (unsigned i = 0; i < s.rules; i++) {
        char text[FW_RULE_TEXT];
        if (s.rule[i].verdict != FW_ALLOW || s.rule[i].passes || s.rule[i].interface != FW_ANY_INTERFACE)
            continue;
        fw_rule_text(&s.rule[i], text);
        shell_eprintf(sh, "note: rule %u is for this network too: %s\n", i + 1, text);
    }
    if (!wifi_ap_alone()) {
        shell_eprintf(sh, wifi_ap_needs_restart()
            ? "The board's own network starts after 'reboot', for the new passphrase.\n"
            : "The board starts its own network now and at every boot, and joins a saved one too.\n");
        return;
    }
    shell_eprintf(sh, wifi_ap_needs_restart()
        ? "The board leaves the network it has joined. Its own starts after 'reboot', for the new passphrase.\n"
        : "The board leaves the network it has joined, and starts its own now and at every boot.\n");
    wifi_reconnect();                       // the station lets go; wifi_ap_poll() starts it
}

static void turn_off(shell_t *sh) {
    if (!settings_network()->ap_on) {
        failed(sh, "it is off already");
        return;
    }
    bool alone = wifi_ap_alone();
    save_t off = {.on = 0};
    if (shell_change_failed(sh, settings_network_change(put, &off)))
        return;
    shell_log_change(sh, "wifi ap: off");
    shell_eprintf(sh, "wifi ap: off. Its rules stay: 'fw' shows them\n");
    wifi_ap_stop();
    wifi_ap_alone();                        // off: the next `on` chooses again
    if (alone)
        wifi_reconnect();
}

// --- settings ------------------------------------------------------------------------------------

typedef struct {
    const char *what, *value;
} set_t;

static const char *set_one(settings_network_t *net, void *arg) {
    const set_t *s = arg;
    if (!strcmp(s->what, "name"))
        return ap_conf_set_name(net, s->value);
    if (!strcmp(s->what, "channel"))
        return ap_conf_set_channel(net, s->value, settings()->wifi_country);
    if (!strcmp(s->what, "address"))
        return ap_conf_set_address(net, s->value);
    if (!strcmp(s->what, "join"))
        return ap_conf_set_join(net, s->value);
    if (!strcmp(s->what, "forward"))
        return ap_conf_set_forward(net, s->value);
    if (!strcmp(s->what, "domain"))
        return ap_conf_set_domain(net, s->value);
    return ap_conf_set_security(net, s->value);
}

static void next_start(shell_t *sh) {
    if (!wifi_ap_on())
        return;
    if (wifi_ap_needs_restart())            // the chip keeps a WPA3 password until it is reset
        shell_eprintf(sh, "takes effect after 'reboot', for the new passphrase: once stopped, the network "
                      "doesn't start before\n");
    else
        shell_eprintf(sh, "takes effect at the next start ('wifi ap off' and 'on', or 'reboot')\n");
}

static void set(shell_t *sh, char *args) {
    char *value = strchr(args, ' ');
    if (value)
        *value++ = '\0';
    if (!value || !*value || (strcmp(args, "name") && strcmp(args, "channel") &&
                              strcmp(args, "address") && strcmp(args, "security") &&
                              strcmp(args, "join") && strcmp(args, "domain") &&
                              strcmp(args, "forward"))) {
        failed(sh, "usage: wifi ap set name <name> | channel <n> | auto | address <address>/<length> | "
                   "security wpa2 | wpa3 | wpa3-wpa2 | join on | off | domain <domain> | forward on | off");
        return;
    }
    bool forward = !strcmp(args, "forward") && !strcmp(value, "on");
    if (forward && !SOS_HAVE_FORWARD) {
        failed(sh, "this firmware can't: it is built without SOS_FEATURE_FORWARD");
        return;
    }
    set_t s = {args, value};
    if (shell_change_failed(sh, settings_network_change(set_one, &s)))
        return;
    shell_log_change(sh, "wifi ap: %s %s", args, value);
    if (forward) {
        uint32_t a;
        uint8_t prefix;
        char net[PREFIX_TEXT];
        ap_conf_address(settings_network(), &a, &prefix);
        prefix_text(a & prefix_mask(prefix), prefix, net);
        shell_eprintf(sh, "note: answers find the way back only if the LAN's router has a route to %s\n"
                          "through this board's address there, which has to stay the same%s\n", net,
                      settings_network()->ap_join ? "" : ".\nIt also needs 'wifi ap set join on'");
    }
    next_start(sh);
}

static void new_key(shell_t *sh) {
    save_t s = {.on = -1};
    if (!new_password(sh, s.password))
        return;
    bool bad = shell_change_failed(sh, settings_network_change(put, &s));
    wifi_psk_wipe(&s, sizeof(s));
    if (bad)
        return;
    shell_log_change(sh, "wifi ap: a new passphrase");
    wifi_ap_key_changed();
    show_key(sh);
    next_start(sh);
}

void wifi_ap_command(shell_t *sh, char *args) {
    while (*args == ' ')
        args++;
    bool on = !strcmp(args, "on"), off = !strcmp(args, "off");
    bool key = !strcmp(args, "key"), renew = !strcmp(args, "key new");
    if (!shell_require_root(sh))
        return;
    // Whoever is in over the network would end their own session, and a passphrase is for the one who
    // has the board (docs/design/access-point.md §6, §9).
    if ((on || off || key || renew) && !shell_require_console(sh))
        return;
    if (!*args) {
        show(sh);
    } else if (on || off || renew || !strncmp(args, "set ", 4)) {
        if (unread(sh) || shell_refused_on_trial(sh, "wifi ap"))
            return;
        if (on)
            turn_on(sh);
        else if (off)
            turn_off(sh);
        else if (renew)
            new_key(sh);
        else
            set(sh, args + 4);
    } else if (key) {
        if (unread(sh))
            return;
        if (settings_network()->ap_password[0])
            show_key(sh);
        else
            failed(sh, "there is none yet: 'wifi ap on' makes one");
    } else {
        failed(sh, "usage: wifi ap [on | off | key [new] | set name|channel|address|security|join|domain|forward <value>]");
    }
}

static const shell_word_t security[] = {{"wpa2", NULL, 0}, {"wpa3", NULL, 0}, {"wpa3-wpa2", NULL, 0},
                                        {"default", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t on_off[] = {{"on", NULL, 0}, {"off", NULL, 0}, {"default", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t channel_words[] = {{"auto", NULL, 0}, {"default", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t or_default[] = {{"default", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t settable[] = {
    {"name", or_default, 0}, {"channel", channel_words, 0}, {"address", or_default, 0},
    {"security", security, 0}, {"join", on_off, 0}, {"domain", or_default, 0},
    {"forward", on_off, 0}, {NULL, NULL, 0}};
static const shell_word_t renewal[] = {{"new", NULL, SHELL_CONSOLE}, {NULL, NULL, 0}};
const shell_word_t wifi_ap_words[] = {
    {"on", NULL, SHELL_CONSOLE}, {"off", NULL, SHELL_CONSOLE}, {"key", renewal, SHELL_CONSOLE},
    {"set", settable, SHELL_ROOT}, {NULL, NULL, 0}};
