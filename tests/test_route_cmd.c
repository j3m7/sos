// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/route_cmd.c: what is typed and shown, who may change a route, the change that could cut
// off its own session, and what a restart finds. The table and the trial are the real ones; lwIP's
// side, flash and the sessions are stood in for.

#include <stdarg.h>

#include "test.h"

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "net/fw_in.h"
#include "net/dns_servers.h"
#include "net/net_trial.h"
#include "net/route_cmd.h"
#include "net/route_out.h"
#include "net/wg.h"
#include "ssh/sshd.h"

#define S 1000000ull
#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

static char out[4096];
static bool failed;
static int changes, logged;
uint64_t fake_now = 100 * S;                // what time_us_64() says
#define now fake_now
static uint64_t due;

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    (void)sh;
    (void)fmt;
    changes++;
}
static char last_log[256];
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
    logged++;
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed = true;
}
void loop_due(uint64_t at_us) {
    due = at_us;
}

struct cyw43_stub cyw43_state;
int lwip_locked;
static bool booting;
static int given;
static route_table_t used;                  // what lwIP's side was given, with the interfaces
void route_out_use(const route_table_t *t) {
    CHECK_EQ(lwip_locked, booting ? 0 : 1);
    route_net_t net[FW_INTERFACES];
    memcpy(net, used.net, sizeof(net));
    used = *t;
    memcpy(used.net, net, sizeof(net));
    given++;
}
route_table_t route_out_table(void) {
    CHECK_EQ(lwip_locked, 1);
    return used;
}
unsigned fw_in_interface(uint32_t address) {
    return address == IP(10, 0, 0, 1) ? FW_WIFI : address == IP(10, 99, 0, 1) ? FW_WG : FW_INTERFACES;
}
static uint32_t peer = IP(5, 6, 7, 8);
void wg_status(wg_status_t *s) {
    memset(s, 0, sizeof(*s));
    s->endpoint.addr = lwip_htonl(peer);
}

static const char *save_err, *unread_why;
static int saves;
static settings_network_t flash;
const settings_network_t *settings_network(void) {
    CHECK(!unread_why);
    return &flash;
}
const char *settings_unread(unsigned id) {
    CHECK_EQ(id, SETREC_NETWORK);
    return unread_why;
}
const char *settings_network_may_save(void) {
    return unread_why ? unread_why : save_err;
}
const char *settings_network_change(settings_network_fn fn, void *arg) {
    const char *why = settings_network_may_save();
    if (why)
        return why;
    saves++;
    return fn(&flash, arg);
}

static const shell_io_t serial = {.name = "console", .console = true}, ssh_io = {.name = "ssh"};
static shell_t console = {.io = &serial, .login_uid = 0, .login_user = "root"};
static shell_t root = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};        // from the LAN
static shell_t later = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t far = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};         // from behind the router
static shell_t tunnel = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t script = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t alice = {.io = &ssh_io, .login_uid = 1000, .login_user = "alice"};
static int dns_used;
void dns_servers_use(void) { dns_used++; }
static uint64_t later_since, tunnel_since = 50 * S;
bool sshd_client(const shell_t *sh, uint32_t *from, uint32_t *to, uint64_t *since_us) {
    if (sh == &script || sh == &console)
        return false;
    *from = sh == &far ? IP(9, 9, 9, 9) : sh == &tunnel ? IP(10, 99, 0, 7) : IP(10, 0, 0, 9);
    *to = sh == &tunnel ? IP(10, 99, 0, 1) : IP(10, 0, 0, 1);
    *since_us = sh == &later ? later_since : sh == &tunnel ? tunnel_since : 50 * S;
    return true;
}
static bool piped;
bool shell_output_piped(const shell_t *sh) {
    (void)sh;
    return piped;
}

static const char *type(shell_t *sh, const char *line) {
    char words[256], *argv[24];
    int argc = 0;
    snprintf(words, sizeof(words), "%s", line);
    for (char *w = strtok(words, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out[0] = '\0';
    failed = false;
    route_commands[0].runv(sh, argc, argv);
    CHECK_EQ(lwip_locked, 0);
    return out;
}
#define SAYS(sh, line, text) do {                               \
        if (!strstr(type(sh, line), text))                      \
            printf("%s: %s\n", line, out);                      \
        CHECK(strstr(out, text));                               \
        CHECK(!failed);                                         \
    } while (0)
#define FAILS(sh, line, text) do {                              \
        int given_ = given, changes_ = changes, saves_ = saves; \
        if (!strstr(type(sh, line), text))                      \
            printf("%s: %s\n", line, out);                      \
        CHECK(strstr(out, text));                               \
        CHECK(failed);                                          \
        CHECK(given == given_ && changes == changes_ && saves == saves_); \
    } while (0)

static void restart(void) {
    booting = true;
    route_boot();
    booting = false;
}

static void reset(void) {
    now += 1000 * S;
    piped = false;
    save_err = unread_why = NULL;
    memset(used.net, 0, sizeof(used.net));
    used.net[FW_WIFI] = (route_net_t){.up = true, .address = IP(10, 0, 0, 1), .prefix = 24,
                                      .gateway = IP(10, 0, 0, 254)};
    route_poll();
    SAYS(&console, "route reset", "no static routes");
    CHECK(!used.routes && !flash.routes);
}
static void tunnel_on(void) {
    used.net[FW_WG] = (route_net_t){.up = true, .address = IP(10, 99, 0, 1), .prefix = 24};
}

TEST(status) {
    reset();
    SAYS(&alice, "route", "10.0.0.0/24         wifi                     connected\n");
    CHECK(strstr(out, "default             10.0.0.254 on wifi       dhcp\n"));
    CHECK(!strstr(out, "static") && !strstr(out, "trial") && !strstr(out, "wg"));
    SAYS(&root, "route add 172.16.0.0/12 10.0.0.2", "route: added: 172.16.0.0/12 10.0.0.2\n");
    SAYS(&root, "route add 192.168.7.7 unreachable", "added: 192.168.7.7 unreachable");
    SAYS(&root, "route add 172.17.0.0/16 192.168.1.2", "what it covers is lost: that gateway isn't on this");
    SAYS(&alice, "route", "172.16.0.0/12       10.0.0.2 on wifi         static\n");
    CHECK(strstr(out, "192.168.7.7         unreachable              static\n"));
    CHECK(strstr(out, "172.17.0.0/16       192.168.1.2 on wifi      static     lost: that gateway"));
    SAYS(&root, "route add default 10.0.0.254", "added: default 10.0.0.254");
    SAYS(&alice, "route", "dhcp       not used: the static one is");
    used.net[FW_WIFI].up = false;
    SAYS(&alice, "route", "static     lost: Wi-Fi is down");
    CHECK(!strstr(out, "connected") && !strstr(out, "dhcp"));
}

TEST(which_way) {
    reset();
    SAYS(&alice, "route get 1.1.1.1", "1.1.1.1: by 10.0.0.254 on wifi, for the route: default (dhcp)\n");
    SAYS(&alice, "route get 10.0.0.77", "by wifi, directly, for the route: 10.0.0.0/24 (connected)");
    type(&root, "route add 172.16.0.0/12 10.0.0.2");
    type(&root, "route add 172.17.0.0/16 unreachable");
    type(&root, "route add 172.18.0.0/16 192.168.1.2");
    SAYS(&alice, "route get 172.16.1.1", "by 10.0.0.2 on wifi, for the route: 172.16.0.0/12 10.0.0.2 (static)");
    SAYS(&alice, "route get 172.17.1.1", "refused, for the route: 172.17.0.0/16 unreachable (static)");
    SAYS(&alice, "route get 172.18.1.1", "lost: that gateway isn't on this Wi-Fi network, for the route: ");
    SAYS(&alice, "route get 127.0.0.1", "no route\n");
    FAILS(&alice, "route get 10.0.0.0/8", "one address");
    FAILS(&alice, "route get example.com", "one address");
    FAILS(&alice, "route get", "usage");
}

TEST(typed) {
    reset();
    FAILS(&root, "route add", "usage: route add");
    FAILS(&root, "route add 10.0.0.0/8", "then comes");
    FAILS(&root, "route add 10.0.0.0/99 wifi", "starts with where to");
    FAILS(&root, "route del 172.16.0.0/12", "no static route to there");
    FAILS(&root, "route del nonsense", "starts with where to");
    FAILS(&root, "route del", "usage");
    FAILS(&alice, "route what", "usage");
    SAYS(&root, "route add 172.16.0.0/12 10.0.0.2", "added");
    SAYS(&root, "route add 172.16.0.0/12 unreachable", "replaced: 172.16.0.0/12 unreachable");
    CHECK(used.routes == 1 && used.fixed[0].target == ROUTE_UNREACHABLE && flash.routes == 1);
    for (int i = 1; i < 8; i++) {
        char line[64];
        snprintf(line, sizeof(line), "route add 172.%d.0.0/16 unreachable", 16 + i);
        SAYS(&root, line, "added");
    }
    FAILS(&root, "route add 1.2.3.4 unreachable", "no room");
    SAYS(&root, "route del 172.16.0.0/12", "deleted: 172.16.0.0/12");
    CHECK(used.routes == 7 && flash.routes == 7);
    SAYS(&root, "route add default wifi", "added: default wifi");
    SAYS(&root, "route del default", "deleted: default");
    SAYS(&root, "route reset", "no static routes");
    CHECK(!used.routes && !flash.routes);
}

TEST(into_the_tunnel) {
    reset();
    memset(&flash, 0, sizeof(flash));
    FAILS(&root, "route add default wg", "isn't set up");
    memcpy(flash.wg_addr, "\x0a\x63\x00\x01", 4);
    flash.wg_prefix = 24;
    SAYS(&root, "route add 10.99.0.0/25 wg", "added: 10.99.0.0/25 wg");
    CHECK(strstr(out, "what it covers is lost: the tunnel is off"));
    FAILS(&root, "route add 172.16.0.0/12 wg", "no such network behind it");
    flash.wg_allowed_count = 1;
    memcpy(flash.wg_allowed[0], "\xac\x10\x00\x00\x0c", 5);
    FAILS(&root, "route add 172.16.0.0/12 wg", "'fw policy wg closed'");
    flash.policies = 1;
    flash.policy[0][0] = FW_WG;
    SAYS(&root, "route add 172.16.0.0/12 wg", "added");
    FAILS(&root, "route add default wg", "no such network behind it");
    memset(flash.wg_allowed[0], 0, 5);
    FAILS(&root, "route add default wg", "no DNS servers");
    FAILS(&root, "route add 128.0.0.0/1 wg 1", "a route is");
    SAYS(&root, "route add 0.0.0.0/1 wg", "added");                     // half of it isn't the default
    FAILS(&root, "route add 128.0.0.0/1 wg", "no DNS servers");
    SAYS(&root, "route add 0.0.0.0/1 wifi", "replaced");
    SAYS(&root, "route add 128.0.0.0/1 wifi", "added");
    SAYS(&root, "route add default wg", "added");                       // under the two halves
    FAILS(&root, "route del 0.0.0.0/1", "no DNS servers");
    FAILS(&root, "route add 0.0.0.0/1 unreachable", "no DNS servers");
    SAYS(&root, "route del default", "deleted");
    SAYS(&root, "route del 128.0.0.0/1", "deleted");
    SAYS(&root, "route add 0.0.0.0/1 wg", "replaced");
    flash.wg_dns_count = 1;
    tunnel_on();
    SAYS(&root, "route add 128.0.0.0/1 wg", "added");
    SAYS(&root, "route add default wg", "added: default wg\n");
    SAYS(&far, "route del 128.0.0.0/1", "deleted");                     // a LAN's session goes on
    SAYS(&alice, "route get 1.1.1.1", "by wg, directly, for the route: 0.0.0.0/1 wg (static)");
    // The session's own address is a DNS server's in the tunnel: it couldn't come in any more.
    SAYS(&root, "route del default", "deleted");
    memcpy(flash.wg_dns[0], "\x0a\x00\x00\x09", 4);
    SAYS(&root, "route add default wg", "In use for 60 s");
    now += 61 * S;
    route_poll();
    memcpy(flash.wg_dns[0], "\x0a\x40\x00\x01", 4);
    SAYS(&root, "route add default wg", "added");
    used.pinned[0] = IP(10, 64, 0, 1);
    SAYS(&alice, "route", "10.64.0.1           wg                       wg         the tunnel's DNS server");
    used.pinned[0] = 0;
    out[0] = '\0';
    route_tunnel_note(&root);
    CHECK(!*out);
    flash.wg_allowed_count = 0;
    route_tunnel_note(&root);
    CHECK(strstr(out, "The route default wg no longer works: the tunnel's peer has no such network"));
    CHECK(!strstr(out, "10.99.0.0/25"));
    memset(&flash, 0, sizeof(flash));
}

TEST(rights) {
    static const char *const roots[] = {"route add 1.2.3.4 unreachable", "route reset", "route keep"};
    reset();
    for (unsigned i = 0; i < 3; i++) {
        FAILS(&alice, roots[i], "needs root");
        FAILS(&script, roots[i], "only from an SSH session or on the console");
        piped = true;
        FAILS(&root, roots[i], "type a change at the prompt");
        FAILS(&console, roots[i], "type a change at the prompt");
        piped = false;
    }
    FAILS(&alice, "route del default", "needs root");
}

// What changes the way back to the session's own address, or keeps it out, is on trial.
TEST(cut_off) {
    static const struct {
        shell_t *who;
        const char *line;
        bool trial;
    } t[] = {
        {&root, "route add default 10.0.0.2", false},               // on the LAN: no gateway to it
        {&root, "route add default unreachable", false},
        {&root, "route add 10.0.0.9 unreachable", true},
        {&root, "route add 10.0.0.0/25 unreachable", true},
        {&root, "route add 10.0.0.0/8 unreachable", false},         // its own subnet is longer
        {&far, "route add default 10.0.0.2", true},                 // answers would go another way
        {&far, "route add default 10.0.0.254", false},              // the same as now
        {&far, "route add 9.0.0.0/8 10.0.0.2", true},
        {&far, "route add 9.0.0.0/8 unreachable", true},
        {&far, "route add 8.0.0.0/8 unreachable", false},
        {&tunnel, "route add 10.99.0.0/25 unreachable", true},
        {&tunnel, "route add 5.6.7.8 unreachable", true},           // the tunnel's peer
        {&tunnel, "route add 5.0.0.0/8 10.0.0.2", true},
        {&tunnel, "route add 6.0.0.0/8 10.0.0.2", false},
        {&console, "route add 10.0.0.9 unreachable", false},
        {&console, "route add default 10.0.0.2", false},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        reset();
        tunnel_on();
        int n = saves;
        SAYS(t[i].who, t[i].line, t[i].trial ? "In use for 60 s" : "added");
        CHECK_EQ(used.routes, 1);
        CHECK_EQ(saves - n, t[i].trial ? 0 : 1);
        now += 60 * S;
        route_poll();
        CHECK_EQ(used.routes, t[i].trial ? 0 : 1);
        CHECK_EQ(flash.routes, t[i].trial ? 0 : 1);
    }
    // Taking one away does it too.
    reset();
    SAYS(&console, "route add 9.0.0.0/8 10.0.0.2", "added");
    SAYS(&far, "route del 9.0.0.0/8", "In use for 60 s");
    CHECK(!used.routes);
    now += 60 * S;
    SAYS(&far, "route reset", "In use for 60 s");
    CHECK(!used.routes && flash.routes == 1);
    now += 60 * S;
    route_poll();
    CHECK_EQ(used.routes, 1);
}

// The time servers and the tunnel's peer don't follow the routes, so a session through the tunnel
// may change the default one too.
TEST(default_from_the_tunnel) {
    reset();
    tunnel_on();
    int before = dns_used;
    SAYS(&tunnel, "route add default unreachable", "added");
    CHECK(dns_used > before);                               // lwIP's DNS servers follow
    SAYS(&tunnel, "route del default", "deleted");
    // Another gateway to its peer is still tried first.
    SAYS(&tunnel, "route add default 10.0.0.2", "In use for 60 s");
    tunnel_since = now + 1;
    now += S;
    SAYS(&tunnel, "route keep", "kept");
    tunnel_since = 50 * S;
    // With a way of its own to the peer, no new session would show that the router is wrong.
    reset();
    tunnel_on();
    SAYS(&root, "route add 5.6.7.8 10.0.0.3", "added");
    FAILS(&tunnel, "route add default 10.0.0.2", "can't show that it works");
    FAILS(&tunnel, "route add 128.0.0.0/1 10.0.0.2", "can't show that it works");
    SAYS(&tunnel, "route add default unreachable", "added");
    SAYS(&tunnel, "route add 6.0.0.0/8 10.0.0.2", "added");
    SAYS(&root, "route add default 10.0.0.2", "replaced");
}

TEST(on_trial) {
    reset();
    SAYS(&far, "route add default 10.0.0.2", "In use for 60 s");
    due = 0;
    route_poll();
    CHECK_EQ(due, now + 60 * S);                            // the main loop wakes for it
    now += 20 * S;
    SAYS(&alice, "route", "goes back in 40 s, unless 'route keep'");
    FAILS(&console, "route add 1.2.3.4 unreachable", "still on trial: 'route keep' it first");
    FAILS(&far, "route keep", "log in again");
    save_err = "writing them to flash failed";
    later_since = now;
    now += S;
    FAILS(&later, "route keep", "writing them to flash failed");
    save_err = NULL;
    SAYS(&later, "route keep", "kept");
    CHECK_EQ(flash.routes, 1);
    now += 100 * S;
    logged = 0;
    route_poll();
    CHECK(used.routes == 1 && !logged);
    FAILS(&later, "route keep", "no change is on trial");
    reset();
    SAYS(&far, "route add default 10.0.0.2", "In use for 60 s");
    now += 60 * S;
    logged = 0;
    CHECK(strstr(type(&console, "route keep"), "no change is on trial") && failed);     // over, though
    CHECK(!used.routes && !flash.routes && logged == 1);                                // nobody looked yet
    // The filter's trial and this one are one.
    CHECK(net_trial_begin(NET_TRIAL_FW, now));
    FAILS(&root, "route add 1.2.3.4 unreachable", "still on trial: 'fw keep' it first");
    FAILS(&console, "route keep", "'fw keep'");
    route_poll();
    CHECK_EQ(net_trial(), NET_TRIAL_FW);
    net_trial_end(NET_TRIAL_FW);
}

TEST(restarts) {
    reset();
    flash.wg_on = 1;                                        // the tunnel's are in the same record
    SAYS(&root, "route add 172.16.0.0/12 10.0.0.2", "added");
    SAYS(&root, "route add default unreachable", "added");
    SAYS(&far, "route add 9.0.0.0/8 10.0.0.2", "In use for 60 s");
    restart();
    CHECK(used.routes == 2 && !used.unread && net_trial() == NET_TRIAL_NONE);
    CHECK(used.fixed[0].gateway == IP(10, 0, 0, 2) && used.fixed[1].target == ROUTE_UNREACHABLE);
    CHECK_EQ(flash.wg_on, 1);
    save_err = "new firmware is on trial";
    FAILS(&root, "route del default", "new firmware is on trial");
    FAILS(&far, "route add 9.0.0.0/8 10.0.0.2", "new firmware is on trial");    // no trial either
    FAILS(&console, "route reset", "new firmware is on trial");
    save_err = NULL;
    SAYS(&far, "route add 9.0.0.0/8 10.0.0.2", "In use for 60 s");
    route_forget();                                         // `config reset`, the trial or not
    CHECK(!used.routes && !used.unread && net_trial() == NET_TRIAL_NONE);
    now += 60 * S;
    route_poll();
    CHECK(!used.routes);
}

// Not read, or not understood: no default route.
TEST(unread) {
    reset();
    SAYS(&root, "route add 172.16.0.0/12 10.0.0.2", "added");
    unread_why = "the saved network settings are damaged";
    logged = 0;
    restart();
    CHECK(used.unread && !used.routes && logged == 1);
    SAYS(&console, "route", "There is no default route: the saved network settings are damaged\n");
    CHECK(strstr(out, "dhcp       not used\n"));
    SAYS(&console, "route get 1.1.1.1", "no route: the saved ones can't be read");
    FAILS(&console, "route add default wifi", "are damaged");
    FAILS(&console, "route reset", "are damaged");
    int n = given;
    route_poll();
    CHECK_EQ(given, n);
    memset(&flash, 0, sizeof(flash));                       // `fw reset`, or `setup`
    unread_why = NULL;
    route_poll();
    CHECK(!used.unread && !used.routes && given == n + 1);
    flash.routes = 1;
    flash.route[0][5] = 77;                                 // the record passed, the routes don't
    restart();
    CHECK(used.unread);
    SAYS(&console, "route", "the saved routes can't be used");
    FAILS(&console, "route add default wifi", "'route reset' erases them");
    SAYS(&console, "route reset", "no static routes");
    CHECK(!used.unread && !flash.routes);
}

// A Wi-Fi network that claims public addresses is told once, if there are routes it could take from.
TEST(public_wifi) {
    reset();
    logged = 0;
    used.net[FW_WIFI] = (route_net_t){.up = true, .address = IP(1, 1, 1, 9), .prefix = 1, .gateway = IP(1, 1, 1, 1)};
    route_poll();
    CHECK_EQ(logged, 0);
    SAYS(&console, "route add 8.8.8.8 unreachable", "added");
    route_poll();
    route_poll();
    CHECK(logged == 1 && strstr(last_log, "0.0.0.0/1 isn't a private one"));
    SAYS(&alice, "route", "not a private subnet: static routes come first");
}

TEST_MAIN(restart(); RUN(status); RUN(which_way); RUN(typed); RUN(into_the_tunnel); RUN(rights); RUN(cut_off); RUN(default_from_the_tunnel); RUN(on_trial);
          RUN(restarts); RUN(unread); RUN(public_wifi);)
