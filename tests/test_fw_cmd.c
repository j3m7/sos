// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw_cmd.c: who may change the filter, what is typed and shown, a change on trial from
// the first word to `fw keep`. The rules themselves are the real ones; lwIP's side is stood in for.

#include <stdarg.h>

#include "test.h"

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "net/fw_cmd.h"
#include "net/fw_in.h"
#include "net/fw_live.h"
#include "net/net_trial.h"
#include "ssh/sshd.h"

#define S 1000000ull

static char out[4096];
static bool failed;
static int changes, went_back;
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
static char logged[256];
static int lines;
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    if (!strncmp(logged, "fw: refused ", 12))
        lines++;
    else
        went_back++;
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
static fw_set_t used;                       // what the filter was given
static int given, closing;
static bool booting;
void fw_in_use(const fw_set_t *s) {
    CHECK_EQ(lwip_locked, booting ? 0 : 1);
    used = *s;
    given++;
}
fw_in_stats_t fw_in_stats(unsigned interface) {
    CHECK_EQ(lwip_locked, 1);
    return (fw_in_stats_t){.dropped = 100 + interface, .refused = 200, .limited = 300};
}
static uint32_t count[FW_NO_RULE + FW_INTERFACES];
uint32_t fw_in_refusals(unsigned rule) {
    CHECK_EQ(lwip_locked, 1);
    CHECK(rule < FW_NO_RULE + FW_INTERFACES);
    return count[rule];
}
static fw_refused_t refused;
bool fw_in_any_refused(void) {
    return refused.n;
}
bool fw_in_refused(fw_refused_t *r) {
    CHECK_EQ(lwip_locked, 1);
    *r = refused;
    refused.n = 0;
    return r->n;
}
static uint32_t passed_on;
uint32_t fw_in_passed(unsigned interface) {
    CHECK_EQ(lwip_locked, 1);
    return passed_on * (interface + 1);
}
unsigned fw_in_interface(uint32_t address) {
    CHECK_EQ(lwip_locked, 1);
    return address == 0x0a000001 ? FW_WIFI : address == 0x0a630001 ? FW_WG : FW_INTERFACES;
}
unsigned fw_in_close(void) {
    CHECK_EQ(lwip_locked, 1);
    closing++;
    return 1;
}

static setrec_status_t net_record = SETREC_NEVER;
static const char *replace_err, *save_err, *unread_why;
static int replaced;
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
    if (unread_why || save_err)
        return unread_why ? unread_why : save_err;
    return fn(&flash, arg);
}
setrec_status_t settings_record(unsigned id, setrec_info_t *info) {
    CHECK(id == SETREC_NETWORK && !info);
    return net_record;
}
const char *settings_network_replace(settings_network_fn fn, void *arg) {
    if (replace_err)
        return replace_err;
    memset(&flash, 0, sizeof(flash));
    CHECK(!fn(&flash, arg));
    net_record = SETREC_OK;
    unread_why = NULL;
    replaced++;
    return NULL;
}

static const shell_io_t serial = {.name = "console", .console = true}, ssh_io = {.name = "ssh"};
static shell_t console = {.io = &serial, .login_uid = 0, .login_user = "root"};
static shell_t root = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t later = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t script = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t alice = {.io = &ssh_io, .login_uid = 1000, .login_user = "alice"};
static shell_t tunnel = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};
static shell_t stray = {.io = &ssh_io, .login_uid = 0, .login_user = "root"};      // to an address no longer ours
static uint64_t later_since;
bool sshd_client(const shell_t *sh, uint32_t *from, uint32_t *to, uint64_t *since_us) {
    if (sh == &script || sh == &console)
        return false;
    *from = 0x0a000009;
    *to = sh == &stray ? 0x0a0000ff : sh == &tunnel ? 0x0a630001 : 0x0a000001;
    *since_us = sh == &later ? later_since : 50 * S;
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
    fw_commands[0].runv(sh, argc, argv);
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
        int given_ = given, changes_ = changes;                 \
        if (!strstr(type(sh, line), text))                      \
            printf("%s: %s\n", line, out);                      \
        CHECK(strstr(out, text));                               \
        CHECK(failed);                                          \
        CHECK_EQ(given, given_);                                \
        CHECK_EQ(changes, changes_);                            \
    } while (0)

static void reset(void) {
    now += 1000 * S;
    fw_poll();
    SAYS(&console, "fw reset", "no rules, wifi and wg are open, ap is closed");
    CHECK_EQ(used.rules, 0);
}

static const char *polled(fw_refused_t r) {
    refused = r;
    logged[0] = '\0';
    fw_poll();
    CHECK_EQ(lwip_locked, 0);
    return logged;
}
#define LOGS(text, ...) do {                                    \
        const char *said = polled((fw_refused_t){__VA_ARGS__}); \
        if (strcmp(said, text))                                 \
            printf("logged: %s\n", said);                       \
        CHECK(!strcmp(said, text));                             \
    } while (0)

TEST(counts) {
    reset();
    SAYS(&root, "fw drop http", "rule 1 added");
    SAYS(&root, "fw allow udp", "rule 2 added");
    SAYS(&root, "fw reject ping", "rule 3 added");
    count[0] = 12;
    count[1] = 5;                           // never shown: it lets in
    count[2] = 7;
    count[FW_NO_RULE + FW_AP] = 3;
    SAYS(&alice, "fw", " 1  drop http from any on any  (refused 12)\n 2  allow udp from any on any\n"
                       " 3  reject ping from any on any  (refused 7)\n"
                       "on ap no rule fits  (refused 3)\n");
    CHECK(!strstr(out, "on wifi no rule"));
    memset(count, 0, sizeof(count));
    SAYS(&alice, "fw", " 1  drop http from any on any  (refused 0)\n");
    CHECK(!strstr(out, "no rule fits"));
    reset();
}

TEST(the_log_line) {
    now += 10000 * S;
    LOGS("");
    LOGS("fw: refused tcp 22 from 192.168.1.9 port 51234 on wifi, by rule 2", .n = 1, .from = 0xc0a80109,
         .from_port = 51234, .number = 22, .protocol = FW_TCP, .interface = FW_WIFI, .rule = 1);
    now += 61 * S;
    LOGS("fw: refused 37 since the last line; the last: icmp 8 from 10.99.0.7 on wg, no rule lets it in", .n = 37, .from = 0x0a630007,
         .number = 8, .protocol = FW_ICMP, .interface = FW_WG, .rule = -1);
    now += 121 * S;
    LOGS("fw: refused proto 47 from 10.99.0.7 on ap, by rule 24 of then", .n = 1, .from = 0x0a630007,
         .protocol = 47, .interface = FW_AP, .rule = 23, .before = true);
    now += 241 * S;
    LOGS("fw: refused tcp 22 from 10.99.0.7 port 9 on wg, no rule let it in then", .n = 1, .from = 0x0a630007,
         .from_port = 9, .number = 22, .protocol = FW_TCP, .interface = FW_WG, .rule = -1, .before = true);
    now += 481 * S;
    LOGS("fw: refused 4294967295 since the last line; the last: udp 65535 from 255.255.255.255 port 65535 on wifi, by rule 24 of then",
         .n = UINT32_MAX, .from = UINT32_MAX, .from_port = 65535, .number = 65535, .protocol = FW_UDP, .rule = 23,
         .before = true);
}

// A flood: 7 lines in the first hour or so, then one in 64 minutes. It begins again an hour after such a gap.
TEST(the_log_isnt_filled) {
    const fw_refused_t r = {.n = 5, .protocol = FW_TCP, .rule = -1};
    now += 10000 * S;
    int at = lines;
    uint64_t t0 = now, before = 0;
    static const unsigned gaps[] = {1, 2, 4, 8, 16, 32, 64, 64, 64};
    polled(r);
    CHECK_EQ(lines, at + 1);
    for (unsigned g = 0; g < sizeof(gaps) / sizeof(*gaps); g++) {
        before = now;
        int had = lines;
        while (lines == had && now < t0 + 100000 * S) {
            now += S;
            polled(r);
        }
        CHECK_EQ((now - before) / S, gaps[g] * 60);
    }
    now += (64 + 59) * 60 * S;              // the gap, and nearly an hour more: it goes on as it was
    polled(r);
    before = (uint64_t)lines;
    now += 63 * 60 * S;
    polled(r);
    CHECK_EQ(lines, (int)before);
    now += (1 + 60) * 60 * S;
    polled(r);
    CHECK_EQ(lines, (int)before + 1);
    now += 60 * S;
    polled(r);
    CHECK_EQ(lines, (int)before + 2);
}

TEST(status) {
    reset();
    SAYS(&alice, "fw", "no rules");
    CHECK(strstr(out, "wifi       open        100      200             300"));
    CHECK(strstr(out, "wg         open        101      200             300"));
    CHECK(strstr(out, "ap         closed"));
    SAYS(&root, "fw drop http", "rule 1 added: drop http from any on any\n");
    SAYS(&root, "fw policy wg closed", "wg is closed");
    SAYS(&alice, "fw", " 1  drop http from any on any  (refused 0)\n");
    CHECK(strstr(out, "wg         closed"));
    CHECK(!strstr(out, "trial"));
    CHECK(!used.open[FW_WG] && used.open[FW_WIFI] && used.rules == 1);
}

// With strangers behind the tunnel a reset doesn't open it to them.
TEST(reset_with_networks_behind_the_tunnel) {
    reset();
    SAYS(&root, "fw policy wg closed", "wg is closed");
    flash.wg_allowed_count = 1;
    SAYS(&console, "fw drop http", "added");
    SAYS(&console, "fw reset", "no rules, wifi is open, ap is closed; wg stays closed");
    CHECK(!used.rules && !used.open[FW_WG] && used.open[FW_WIFI] && flash.policies == 1);
    SAYS(&console, "fw policy wg open", "wg is open");
    SAYS(&console, "fw reset", "no rules, wifi and wg are open, ap is closed");
    CHECK_EQ(flash.policies, 1);
    flash.wg_allowed_count = 0;
    reset();
    CHECK_EQ(flash.policies, 0);
}

TEST(rights) {
    static const char *const roots[] = {"fw allow ssh", "fw drop any", "fw reject udp", "fw del 1",
                                        "fw policy wifi closed", "fw keep", "fw close", "fw reset"};
    reset();
    for (unsigned i = 0; i < 8; i++) {
        FAILS(&alice, roots[i], "needs root");
        if (strcmp(roots[i], "fw del 1"))
            FAILS(&script, roots[i], "only from an SSH session or on the console");
        if (strcmp(roots[i], "fw del 1"))
            FAILS(&stray, roots[i], "only from an SSH session or on the console");
    }
}

// A script's line and watch's: the shell is the caller's own, session and all.
TEST(not_from_a_script) {
    reset();
    SAYS(&root, "fw drop ssh", "In use for 60 s");
    later_since = now + 1;
    piped = true;
    FAILS(&later, "fw keep", "type a change at the prompt");
    FAILS(&console, "fw keep", "type a change at the prompt");
    now += 60 * S;
    fw_poll();
    FAILS(&root, "fw drop ssh", "type a change at the prompt");
    FAILS(&console, "fw policy wifi closed", "type a change at the prompt");
    FAILS(&console, "fw close", "type a change at the prompt");
    SAYS(&root, "fw", "no rules");
    SAYS(&root, "fw test ssh from 1.2.3.4", "let in");
    piped = false;
}

// Under a closed policy what lets the caller in is a rule: taking it away is a lockout too.
TEST(deleting_can_lock_out) {
    reset();
    SAYS(&root, "fw allow ssh from 10.0.0.0/24", "rule 1 added");
    SAYS(&root, "fw policy wifi closed", "wifi is closed");
    SAYS(&root, "fw reject ssh at 1", "In use for 60 s");
    now += 60 * S;
    SAYS(&root, "fw del 1", "In use for 60 s");
    fw_forget();                                        // `config reset`, the trial or not
    CHECK(used.open[FW_WIFI] && !used.rules);
    now += 60 * S;
    went_back = 0;
    fw_poll();
    CHECK_EQ(went_back, 0);
    CHECK(used.open[FW_WIFI] && !used.rules);
}

TEST(rules_and_places) {
    reset();
    SAYS(&root, "fw allow ping", "rule 1");
    SAYS(&root, "fw drop icmp on wg", "rule 2 added: drop icmp from any on wg");
    SAYS(&root, "fw drop udp 53 from 10.0.0.0/8 at 1", "rule 1 added: drop udp 53 from 10.0.0.0/8 on any");
    SAYS(&root, "fw drop http at 4", "rule 4 added");
    CHECK_EQ(used.rules, 4);
    CHECK(used.rule[0].what == FW_UDP_PORT && used.rule[1].what == FW_ICMP_TYPE &&
          used.rule[2].what == FW_ICMP_ANY && used.rule[3].what == FW_HTTP);
    FAILS(&root, "fw drop http at 6", "the place of a rule");
    FAILS(&root, "fw drop http at 0", "the place of a rule");
    FAILS(&root, "fw drop http at x", "the place of a rule");
    FAILS(&root, "fw drop htp", "say what it is about");
    FAILS(&root, "fw drop", "say what it is about");
    FAILS(&root, "fw drop any from 1.2.3.4 from 1.2.3.4 from 1.2.3.4 from 1.2.3.4 from 1.2.3.4 "
                 "from 1.2.3.4 from 1.2.3.4 from 1.2.3.4 from 1.2.3.4 from 1.2.3.4", "too long");
    SAYS(&root, "fw del 2", "rule 2 deleted: allow ping");
    CHECK(used.rules == 3 && used.rule[1].what == FW_ICMP_ANY && used.rule[2].what == FW_HTTP);
    SAYS(&root, "fw del 3", "rule 3 deleted");
    FAILS(&root, "fw del 3", "no such rule");
    FAILS(&root, "fw del 99999999999999999999", "no such rule");
    while (used.rules < FW_RULES)
        SAYS(&root, "fw drop http at 1", "rule 1 added");
    FAILS(&root, "fw drop http", "no room");
    reset();
    FAILS(&root, "fw del 1", "there are no rules");
    FAILS(&root, "fw policy eth0 open", "usage");
    FAILS(&root, "fw policy wifi shut", "usage");
    FAILS(&root, "fw policy wifi", "usage");
    FAILS(&root, "fw keep now", "usage");
    FAILS(&alice, "fw what", "usage");
}

TEST(would_it_get_in) {
    reset();
    type(&root, "fw drop ssh from 10.1.0.0/16 on wg");
    type(&root, "fw reject udp");
    type(&root, "fw policy wg closed");
    SAYS(&alice, "fw test ssh from 10.1.2.3 on wg", "dropped, without an answer, by rule 1: drop ssh from 10.1.0.0/16 on wg");
    SAYS(&alice, "fw test ssh from 10.1.2.3 on wifi", "let in, by the policy of wifi");
    SAYS(&alice, "fw test ssh from 10.1.2.3", "let in, by the policy of wifi");
    SAYS(&alice, "fw test ping from 10.1.2.3 on wg", "dropped, without an answer, by the policy of wg");
    SAYS(&alice, "fw test udp 99 from 10.1.2.3", "refused, with an answer, by rule 2");
    SAYS(&alice, "fw test tcp 22 from 10.1.2.3 on wg", "by rule 1");
    SAYS(&alice, "fw test proto 47 from 10.1.2.3", "let in");
    type(&root, "fw drop icmp 13 at 1");
    SAYS(&alice, "fw test icmp 13 from 10.1.2.3", "by rule 1");
    SAYS(&alice, "fw test ping from 10.1.2.3", "let in");
    FAILS(&alice, "fw test ssh", "from which address");
    FAILS(&alice, "fw test ssh from 10.0.0.0/8", "from which address");
    FAILS(&alice, "fw test udp from 10.1.2.3", "one at a time");
    FAILS(&alice, "fw test any from 10.1.2.3", "one at a time");
    FAILS(&alice, "fw test proto 6 from 10.1.2.3", "one at a time");
    FAILS(&alice, "fw test", "say what");
}

TEST(on_trial) {
    reset();
    SAYS(&root, "fw drop ssh", "In use for 60 s");
    CHECK_EQ(used.rules, 1);
    due = 0;
    fw_poll();
    CHECK_EQ(due, now + 60 * S);            // the main loop wakes for it
    now += 20 * S;
    fw_poll();
    CHECK_EQ(used.rules, 1);
    SAYS(&alice, "fw", "goes back in 40 s");
    FAILS(&console, "fw allow ping", "still on trial");
    FAILS(&root, "fw close", "on trial");
    FAILS(&root, "fw keep", "log in again");
    later_since = now;
    now += 1 * S;
    SAYS(&later, "fw keep", "kept");
    now += 100 * S;
    went_back = 0;
    fw_poll();
    CHECK_EQ(went_back, 0);
    CHECK_EQ(used.rules, 1);
    FAILS(&later, "fw keep", "no change is on trial");
    FAILS(&root, "fw close", "end your own session");
    CHECK_EQ(closing, 0);
    SAYS(&console, "fw close", "1 connection closed");
    CHECK_EQ(closing, 1);
    reset();
    CHECK(net_trial_begin(NET_TRIAL_ROUTE, now));               // a route's: there is one trial
    FAILS(&root, "fw drop http", "still on trial: 'route keep' it first");
    FAILS(&console, "fw keep", "'route keep'");
    SAYS(&alice, "fw", "unless 'route keep'");
    net_trial_end(NET_TRIAL_ROUTE);
    SAYS(&root, "fw drop ssh on wg", "rule 1 added");           // this session came over Wi-Fi
    reset();
    SAYS(&tunnel, "fw drop ssh on wg", "In use for 60 s");
    now += 60 * S + 1;
    fw_poll();
    CHECK_EQ(used.rules, 0);
    went_back = 0;
    SAYS(&root, "fw policy wifi closed", "In use for 60 s");
    now += 60 * S;
    SAYS(&alice, "fw", "wifi       open");              // over, before the main loop saw it
    CHECK_EQ(went_back, 1);
    CHECK(used.open[FW_WIFI]);
    fw_poll();
    CHECK_EQ(went_back, 1);
    SAYS(&console, "fw policy wifi closed", "wifi is closed");      // the console isn't filtered
}

// The way out of network settings that can't be read.
TEST(reset_replaces_a_damaged_record) {
    reset();
    CHECK(!replaced);
    net_record = SETREC_DAMAGED;
    replace_err = "writing them to flash failed";
    CHECK(strstr(type(&console, "fw reset"), "writing them to flash failed") && failed);
    replace_err = NULL;
    SAYS(&console, "fw reset", "start anew");
    CHECK_EQ(replaced, 1);
    reset();
    CHECK_EQ(replaced, 1);
}

static void restart(void) {
    booting = true;
    fw_boot();
    booting = false;
}

TEST(restarts) {
    reset();
    memcpy(flash.wg_host, "peer", 5);                   // the tunnel's settings are in the same record
    flash.wg_on = 1;
    SAYS(&root, "fw drop http", "rule 1 added");
    SAYS(&root, "fw policy wg closed", "wg is closed");
    SAYS(&root, "fw drop ssh", "In use for 60 s");
    restart();
    CHECK(used.rules == 1 && !used.open[FW_WG] && used.open[FW_WIFI]);
    SAYS(&root, "fw drop ssh", "In use for 60 s");
    SAYS(&console, "fw keep", "kept");
    restart();
    CHECK_EQ(used.rules, 2);
    save_err = "new firmware is on trial";
    FAILS(&root, "fw allow ping", "new firmware is on trial");
    FAILS(&root, "fw drop ssh on wifi", "new firmware is on trial");    // no trial that can't be kept
    FAILS(&root, "fw del 1", "new firmware is on trial");
    FAILS(&console, "fw reset", "new firmware is on trial");
    save_err = NULL;
    reset();
    SAYS(&root, "fw drop ssh", "In use for 60 s");
    save_err = "writing them to flash failed";
    FAILS(&console, "fw keep", "writing them to flash failed");
    save_err = NULL;
    SAYS(&alice, "fw", "goes back in 60 s");
    reset();
    restart();
    CHECK(!used.rules && used.open[FW_WIFI] && used.open[FW_WG]);
    CHECK(flash.wg_on == 1 && !strcmp(flash.wg_host, "peer"));
}

// Settings that can't be read close the network; the console gets it back.
TEST(unread) {
    reset();
    SAYS(&root, "fw allow any", "rule 1");
    unread_why = "the saved network settings are damaged";
    net_record = SETREC_DAMAGED;
    went_back = 0;
    restart();
    CHECK_EQ(went_back, 1);                                             // logged
    CHECK(!used.rules && !used.open[FW_WIFI] && !used.open[FW_WG]);
    SAYS(&console, "fw", "Every interface is closed: the saved network settings are damaged\n");
    CHECK(strstr(out, "wifi       closed"));
    FAILS(&console, "fw policy wifi open", "are damaged");
    int n = given;
    fw_poll();
    CHECK(given == n && went_back == 1);
    piped = true;
    int had = replaced;
    FAILS(&console, "fw reset", "type a change at the prompt");
    CHECK_EQ(replaced, had);
    piped = false;
    SAYS(&console, "fw reset", "start anew");
    CHECK(used.open[FW_WIFI] && used.open[FW_WG] && !used.rules);
    CHECK(!strstr(type(&console, "fw"), "Every interface"));
    // `setup` replaced them: what is saved now counts, without a restart.
    unread_why = "the saved settings are damaged";
    restart();
    CHECK(!used.open[FW_WIFI]);
    unread_why = NULL;
    fw_poll();
    CHECK(used.open[FW_WIFI] && used.open[FW_WG]);
    n = given;
    fw_poll();
    CHECK_EQ(given, n);
    unread_why = "the saved settings are damaged";
    restart();
    fw_forget();                                                        // `config reset`
    CHECK(used.open[FW_WIFI]);
    unread_why = NULL;
    n = given;
    fw_poll();
    CHECK_EQ(given, n);
}

TEST(for_other_hosts) {
    reset();
    SAYS(&root, "fw allow tcp 22 from 10.0.0.9 to 192.168.7.10 on wifi",
         "rule 1 added: allow tcp 22 from 10.0.0.9 to 192.168.7.10 on wifi\n");
    SAYS(&root, "fw drop http", "rule 1 added: drop http");         // those about the board come first
    SAYS(&root, "fw drop udp to any on ap at 1", "rule 2 added: drop udp from any to any on ap\n");
    CHECK(used.rules == 3 && !used.rule[0].passes && used.rule[1].passes && used.rule[2].passes);
    CHECK(flash.rules == 1 && flash.passes == 2);
    SAYS(&alice, "fw test tcp 22 from 10.0.0.9 to 192.168.7.10 on wifi", "let in, by rule 3");
    SAYS(&alice, "fw test tcp 22 from 10.0.0.8 to 192.168.7.10 on wifi", "dropped: only answers pass");
    SAYS(&alice, "fw test tcp 80 from 192.168.7.10 to 10.0.0.8 on ap", "let through, as all");
    SAYS(&alice, "fw test udp 53 from 192.168.7.10 to 10.0.0.8 on ap", "dropped, without an answer, by rule 2");
    FAILS(&alice, "fw test tcp 80 from 192.168.7.10 to any on ap", "say to which address");
    FAILS(&alice, "fw test tcp 80 from 192.168.7.10 to 10.0.0.8", "say 'on ap' or 'on wifi'");
    FAILS(&root, "fw allow ssh to any", "name a service by its port");
    FAILS(&root, "fw allow tcp to any on wg", "nothing passes from or to the tunnel");
    CHECK(!strstr(type(&alice, "fw"), "let through"));
    passed_on = 5;
    SAYS(&alice, "fw", "let through: 15 from ap to wifi, 5 from wifi to ap\n");
    passed_on = 0;
    for (unsigned i = 0; i < FW_PASS_RULES - 2; i++)
        SAYS(&root, "fw drop udp to any on ap", "added");
    FAILS(&root, "fw drop udp to any on ap", "no room: 8 rules with 'to'");
    SAYS(&root, "fw drop ssh from 9.9.9.9", "rule 2 added");
    SAYS(&root, "fw del 2", "deleted");
    for (unsigned i = 0; i < FW_PASS_RULES - 2; i++)
        SAYS(&root, "fw del 4", "deleted");
    SAYS(&root, "fw drop tcp from 10.0.0.9 to any", "rule 4 added");    // no matter for one's own session
    SAYS(&root, "fw del 2", "rule 2 deleted: drop udp");
    CHECK(flash.rules == 1 && flash.passes == 2);
    restart();
    CHECK(used.rules == 3 && !used.rule[0].passes && used.rule[1].number == 22);
}

TEST_MAIN(restart(); RUN(for_other_hosts); RUN(status); RUN(counts); RUN(the_log_line); RUN(the_log_isnt_filled); RUN(reset_with_networks_behind_the_tunnel); RUN(rights); RUN(not_from_a_script); RUN(deleting_can_lock_out); RUN(rules_and_places); RUN(would_it_get_in); RUN(on_trial);
          RUN(reset_replaces_a_damaged_record); RUN(restarts); RUN(unread);)
