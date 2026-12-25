// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/route_cmd.h"

#include <stdio.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "net/net_change.h"
#include "net/prefix.h"
#include "net/route_out.h"
#if SOS_HAVE_WIREGUARD
#include "net/wg.h"
#endif

void route_help(shell_t *sh) {
    shell_printf(sh, "route             which way packets leave the board\n");
    shell_printf(sh, "route get <address>  the way to an address\n");
    if (shell_is_root(sh))
        shell_printf(sh, "route add <where> <gateway>|wifi|unreachable, route del|keep|reset  (man route)\n");
}

static void failed(shell_t *sh, const char *why) {
    net_change_failed(sh, "route", why);
}

static route_table_t live, before;          // before: while a trial runs, what it goes back to
static bool unread;                         // the saved settings can't be read

// Hand the routes to lwIP's hooks.
static void use(void) {
    cyw43_arch_lwip_begin();
    route_out_use(&live);
    cyw43_arch_lwip_end();
}

static void load(void) {
    const char *why = settings_unread(SETREC_NETWORK);
    unread = why != NULL;
    net_trial_end(NET_TRIAL_ROUTE);
    memset(&live, 0, sizeof(live));
    live.unread = unread;
    if (!unread) {
        const settings_network_t *net = settings_network();
        if (!route_load(&live, net->route[0], net->routes * (size_t)ROUTE_LEN))
            why = "the saved ones can't be used";
    }
    if (why)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "route: there is no default route: %s", why);
}

void route_boot(void) {
    load();
    route_out_use(&live);                   // without lwIP's lock: there is no network yet
}

// Wi-Fi's subnet takes no addresses from a static route to elsewhere if it isn't a private one
// (routing.md §3). Said once for each network.
static void look_at_wifi(void) {
    static uint32_t seen;
    static uint8_t seen_prefix;
    if (!live.routes && !live.unread)
        return;
    cyw43_arch_lwip_begin();
    route_net_t n = route_out_table().net[FW_WIFI];
    cyw43_arch_lwip_end();
    if (!n.up || !n.address || (n.address == seen && n.prefix == seen_prefix))
        return;
    seen = n.address;
    seen_prefix = n.prefix;
    char text[PREFIX_TEXT];
    prefix_text(n.address & prefix_mask(n.prefix), n.prefix, text);
    if (!route_private(n.address, n.prefix))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "route: Wi-Fi's subnet %s isn't a private one: "
                "saved routes come before it", text);
}

void route_poll(void) {
    if (unread && !settings_unread(SETREC_NETWORK)) {       // damaged settings were replaced
        load();
        use();
    }
    look_at_wifi();
    uint64_t now = time_us_64(), left = net_trial_left(NET_TRIAL_ROUTE, now);
    if (left)
        loop_due(now + left);
    if (!net_trial_over(NET_TRIAL_ROUTE, now))
        return;
    live = before;
    use();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "route: nobody kept the change on trial: it went back");
}

void route_forget(void) {
    unread = false;
    net_trial_end(NET_TRIAL_ROUTE);
    memset(&live, 0, sizeof(live));
    use();
}

// --- what it shows -------------------------------------------------------------------------------

static route_table_t table(void) {
    cyw43_arch_lwip_begin();
    route_table_t t = route_out_table();
    cyw43_arch_lwip_end();
    return t;
}

// "wifi", "192.168.1.1 on wifi".
#define VIA (PREFIX_TEXT + 8)
static const char *via(char out[VIA], unsigned interface, uint32_t gateway) {
    char text[PREFIX_TEXT];
    prefix_text(gateway, 32, text);
    snprintf(out, VIA, "%s%s%s", gateway ? text : "", gateway ? " on " : "",
             fw_interface_name(interface));
    return out;
}

// Why what a route covers is lost; "": it isn't.
static const char *lost(route_state_t state, uint32_t gateway, unsigned interface) {
    switch (state) {
    case ROUTE_DOWN:
        return interface == FW_WIFI ? "lost: Wi-Fi is down" : "lost: the tunnel is off";
    case ROUTE_NO_GATEWAY:
        return gateway ? "lost: that gateway isn't on this Wi-Fi network"
                       : "lost: Wi-Fi has no gateway";
    default:
        return "";
    }
}

static void row(shell_t *sh, uint32_t to, unsigned prefix, const char *by, const char *from,
                const char *note) {
    char text[PREFIX_TEXT] = "default";
    if (prefix)
        prefix_text(to, prefix, text);
    shell_printf(sh, *note ? "%-18s  %-23s  %-9s  %s\n" : "%-18s  %-23s  %s\n", text, by, from, note);
}

static void status(shell_t *sh) {
    const route_table_t t = table();
    const char *why = unread ? settings_unread(SETREC_NETWORK) : NULL;
    char by[VIA];
    bool whole = false;                     // a static default route
    if (t.unread)
        shell_printf(sh, "There is no default route: %s\n", why ? why : "the saved routes can't be used");
    shell_printf(sh, "%-18s  %-23s  %s\n", "to", "by", "from");
    for (unsigned i = 0; i < t.routes; i++) {
        const route_t *r = &t.fixed[i];
        whole = whole || !r->prefix;
        row(sh, r->to, r->prefix,
            r->target < FW_INTERFACES ? via(by, r->target, r->gateway) : "unreachable", "static",
            lost(route_fixed_state(&t, i), r->gateway, r->target));
    }
    for (unsigned i = 0; i < FW_INTERFACES; i++) {
        const route_net_t *n = &t.net[i];
        if (!n->up || !n->address)
            continue;
        bool second = i == FW_WIFI && (t.routes || t.unread) && !route_private(n->address, n->prefix);
        row(sh, n->address & prefix_mask(n->prefix), n->prefix, via(by, i, 0), "connected",
            second ? "not a private subnet: static routes come first" : "");
        if (n->gateway)
            row(sh, 0, 0, via(by, i, n->gateway), "dhcp",
                t.unread ? "not used" : whole ? "not used: the static one is" : "");
    }
    net_change_trial(sh);
}

static void get(shell_t *sh, const char *word) {
    uint32_t to;
    uint8_t prefix;
    if (strchr(word, '/') || !prefix_parse(word, &to, &prefix)) {
        failed(sh, "one address, like 'route get 1.1.1.1'");
        return;
    }
    const route_table_t t = table();
    const route_found_t f = route_find(&t, to);
    char by[VIA], text[ROUTE_TEXT];
    if (f.state == ROUTE_NONE) {
        shell_printf(sh, "%s: no route%s\n", word,
                     t.unread ? ": the saved ones can't be read, so there is no default" : "");
        return;
    }
    if (f.from == ROUTE_STATIC)
        route_text(&t.fixed[f.index], text);
    else if (f.from == ROUTE_LEASE)
        snprintf(text, sizeof(text), "default");
    else
        prefix_text(f.net, f.prefix, text);
    const char *from = f.from == ROUTE_STATIC ? "static" : f.from == ROUTE_LEASE ? "dhcp" : "connected";
    if (f.state == ROUTE_OK)
        shell_printf(sh, "%s: by %s%s, for the route: %s (%s)\n", word, via(by, f.interface, f.gateway),
                     f.gateway ? "" : ", directly", text, from);
    else
        shell_printf(sh, "%s: %s, for the route: %s (%s)\n", word,
                     f.state == ROUTE_REFUSED ? "refused"
                                              : lost(f.state, f.from == ROUTE_STATIC ? t.fixed[f.index].gateway
                                                                                     : 0, f.interface),
                     text, from);
}

// --- changes -------------------------------------------------------------------------------------

static const char *put(settings_network_t *net, void *arg) {
    const route_table_t *t = arg;
    memset(net->route, 0, sizeof(net->route));
    net->routes = t->routes;
    for (unsigned i = 0; i < t->routes; i++)
        route_save(&t->fixed[i], net->route[i]);
    return NULL;
}

static const char *save(route_table_t *t) {
    return settings_network_change(put, t);
}

// Would a new session like this one still get in, and by the way it does now? A tunnel's stands on
// the way to its peer.
static bool lets_in(const route_table_t *next, const net_who_t *w) {
    if (w->console)
        return true;
    const route_table_t now = table();
    route_table_t then = *next;
    memcpy(then.net, now.net, sizeof(then.net));
    if (!route_keeps(&now, &then, w->interface, w->from))
        return false;
#if SOS_HAVE_WIREGUARD
    if (w->interface == FW_WG) {
        wg_status_t s;
        wg_status(&s);
        return route_keeps(&now, &then, FW_WIFI, lwip_ntohl(s.endpoint.addr));
    }
#endif
    return true;
}

// Do both send the rest of the internet (the default, or two of /1 in its place) the same way?
static bool same_default(const route_table_t *a, const route_table_t *b) {
    for (int turn = 0; turn < 2; turn++) {
        const route_table_t *x = turn ? b : a, *y = turn ? a : b;
        for (unsigned i = 0; i < x->routes; i++) {
            const route_t *r = &x->fixed[i];
            bool there = r->prefix > 1;
            for (unsigned k = 0; k < y->routes && !there; k++)
                there = y->fixed[k].to == r->to && y->fixed[k].prefix == r->prefix &&
                        y->fixed[k].target == r->target && y->fixed[k].gateway == r->gateway;
            if (!there)
                return false;
        }
    }
    return true;
}

// Before a restarted board can make a tunnel it asks the time servers, by the default route as a
// rule. A trial wouldn't show that it no longer can. NULL, or why this session can't go from a to b.
static const char *through_tunnel(const net_who_t *w, const route_table_t *a, const route_table_t *b) {
    return w->console || w->interface != FW_WG || same_default(a, b) ? NULL
           : "not from a session through the tunnel, which might not start again after a restart: "
             "change\nthe default route from the Wi-Fi network or on the console";
}

// False: it isn't in use, and why has been said.
static bool change(shell_t *sh, route_table_t *next, const char *what) {
    net_who_t w;
    if (!net_change_who(sh, "route", &w))
        return false;
    const char *why = settings_network_may_save();          // what couldn't be kept isn't tried
    if (why) {
        failed(sh, why);
        return false;
    }
    if (net_trial()) {
        net_change_busy(sh, "route");
        return false;
    }
    why = through_tunnel(&w, &live, next);
    if (why) {
        failed(sh, why);
        return false;
    }
    bool stays = lets_in(next, &w);
    if (stays) {
        why = save(next);
        if (why) {
            failed(sh, why);
            return false;
        }
    } else {
        before = live;
        net_trial_begin(NET_TRIAL_ROUTE, time_us_64());
    }
    live = *next;
    use();
    shell_log_change(sh, "route: %s%s", what, stays ? "" : ", on trial");
    if (stays)
        shell_eprintf(sh, "route: %s\n", what);
    else
        shell_eprintf(sh, "This changes the way to sessions like yours. In use for %u s: log in again and\n"
                          "type 'route keep' there, or it goes back.\n", (unsigned)(NET_TRIAL_US / 1000000));
    return true;
}

// The routes in use, to change. False after saying why not.
static bool begin(shell_t *sh, route_table_t *t) {
    *t = live;
    const char *why = settings_network_may_save();
    if (live.unread) {
        failed(sh, why ? why : "the saved routes can't be used: 'route reset' erases them");
        return false;
    }
    return true;
}

static void add(shell_t *sh, int argc, char **argv) {
    route_table_t t;
    route_t r;
    char line[96], text[ROUTE_TEXT], what[ROUTE_TEXT + 16];
    if (!begin(sh, &t))
        return;
    const char *err = net_change_words(line, sizeof(line), argc, argv, 2)
                          ? route_parse(&r, line) : "usage: route add <where> <gateway>|wifi|unreachable";
    if (!err && r.target == FW_WG)
        err = "routes into the tunnel aren't there yet: a gateway, wifi or unreachable";
    unsigned had = t.routes;
    if (!err && !route_put(&t, &r))
        err = "no room: 8 routes at most";
    if (err) {
        failed(sh, err);
        return;
    }
    route_text(&r, text);
    snprintf(what, sizeof(what), "%s: %s", t.routes > had ? "added" : "replaced", text);
    if (!change(sh, &t, what))
        return;
    const route_table_t now = table();
    for (unsigned i = 0; i < now.routes; i++) {
        const char *note = lost(route_fixed_state(&now, i), r.gateway, r.target);
        if (now.fixed[i].to == r.to && now.fixed[i].prefix == r.prefix && *note)
            shell_eprintf(sh, "route: what it covers is %s\n", note);
    }
}

static void del(shell_t *sh, const char *word) {
    route_table_t t;
    route_t r;
    char what[PREFIX_TEXT + 16], text[PREFIX_TEXT] = "default";
    if (!begin(sh, &t))
        return;
    const char *err = route_parse_to(&r, word);
    if (!err && !route_take(&t, r.to, r.prefix))
        err = "there is no static route to there: 'route' shows them";
    if (err) {
        failed(sh, err);
        return;
    }
    if (r.prefix)
        prefix_text(r.to, r.prefix, text);
    snprintf(what, sizeof(what), "deleted: %s", text);
    change(sh, &t, what);
}

static void keep(shell_t *sh) {
    net_who_t w;
    if (!net_change_who(sh, "route", &w))
        return;
    const char *err = net_trial_may_keep(NET_TRIAL_ROUTE, &w, time_us_64());
    if (!err)
        err = through_tunnel(&w, &before, &live);
    if (!err)
        err = save(&live);
    if (err) {
        failed(sh, err);
        return;
    }
    net_trial_end(NET_TRIAL_ROUTE);
    shell_log_change(sh, "route: the change on trial is kept");
    shell_eprintf(sh, "route: kept\n");
}

static void route_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "";
    route_poll();                           // a trial that is over is over for what follows
    if (argc == 1) {
        status(sh);
        return;
    }
    if (argc == 3 && !strcmp(sub, "get")) {
        get(sh, argv[2]);
        return;
    }
    bool adds = !strcmp(sub, "add"), dels = argc == 3 && !strcmp(sub, "del");
    bool keeps = argc == 2 && !strcmp(sub, "keep"), resets = argc == 2 && !strcmp(sub, "reset");
    if (!adds && !dels && !keeps && !resets) {
        failed(sh, "usage: route [get <address> | add <where> <gateway>|wifi|unreachable | del <where> |\n"
                   "       keep | reset]  (man route)");
        return;
    }
    if (!shell_require_root(sh))
        return;
    if (adds) {
        add(sh, argc, argv);
    } else if (dels) {
        del(sh, argv[2]);
    } else if (keeps) {
        keep(sh);
    } else {
        route_table_t none = {0};
        change(sh, &none, "no static routes");
    }
}

static const shell_word_t route_words[] = {
    {"get", NULL, 0}, {"add", NULL, SHELL_ROOT}, {"del", NULL, SHELL_ROOT},
    {"keep", NULL, SHELL_ROOT}, {"reset", NULL, SHELL_ROOT}, {NULL, NULL, 0},
};
const shell_cmd_t route_commands[] = {
    {"route", NULL, route_command, route_words, 0},
    {0},
};
