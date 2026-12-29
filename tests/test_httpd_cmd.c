// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_cmd.c: who may start and stop the web server, and what `httpd
// check` says to whom, with the server itself stood in for.

#include <stdarg.h>

#include "test.h"

#include "core/heaptag.h"

#include "httpd/httpd.h"
#include "httpd/httpd_cmd.h"
#include "httpd/httpd_rules.h"
#include "httpd_card.h"

static char out[2048];
static bool failed;
static int stop_at;                     // Ctrl-C at this step of a job (0: never)
static int changes;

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
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed = true;
}

static int steps;
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1; step(sh, arg, steps == stop_at); steps++)
        CHECK(steps < 200);
}

static bool boot, unknown;
static int saves;
static const char *save_why;
httpd_boot_t httpd_at_boot(void) {
    return unknown ? HTTPD_BOOT_UNKNOWN : boot ? HTTPD_BOOT_ON : HTTPD_BOOT_OFF;
}
const char *httpd_set_at_boot(bool on) {
    saves++;
    if (!save_why)
        boot = on;
    return save_why;
}

static bool running;
static const char *start_why;
static httpd_status_t st;
const char *httpd_start(void) {
    if (!start_why)
        running = true;
    return start_why;
}
bool httpd_running(void) { return running; }
static const char *why_not;
const char *httpd_why_not(void) { return why_not; }
void httpd_stop(void) { running = false; why_not = NULL; }
void httpd_status(httpd_status_t *o) { *o = st; }
static httpd_conf_t rules;
static const char *reload_why;
static int reloads;
const httpd_conf_t *httpd_rules(void) { return &rules; }
const char *httpd_reload(void) {
    reloads++;
    return reload_why;
}

static const shell_io_t io = {.name = "ssh0"};
static shell_t root = {.io = &io, .login_uid = 0, .login_user = "root"};
static shell_t alice = {.io = &io, .login_uid = ALICE_UID, .login_user = "alice"};
static shell_t nobody = {.io = &io, .login_uid = SHELL_UID_NOBODY, .login_user = ""};

static const char *type(shell_t *sh, const char *a, const char *b) {
    char w[3][64] = {"httpd"};
    char *argv[4] = {w[0], w[1], w[2], NULL};
    int argc = 1;
    if (a)
        snprintf(w[argc++], sizeof(w[0]), "%s", a);
    if (b)
        snprintf(w[argc++], sizeof(w[0]), "%s", b);
    out[0] = '\0';
    failed = false;
    httpd_commands[0].runv(sh, argc, argv);
    return out;
}

TEST(start_and_stop) {
    CHECK(!strcmp(type(&alice, NULL, NULL), "not running, doesn't start at boot\n"));
    why_not = "/var/conf/httpd.conf line 2: no";
    CHECK(!strcmp(type(&alice, NULL, NULL), "not running, doesn't start at boot\n"
                                            "why: /var/conf/httpd.conf line 2: no\n"));
    CHECK(!strcmp(type(&root, "stop", NULL), "httpd: not running\n"));
    CHECK(!strcmp(type(&alice, NULL, NULL), "not running, doesn't start at boot\n"));
    CHECK(strstr(type(&alice, "start", NULL), "needs root") != NULL);
    CHECK(failed && !running);
    start_why = "the port is in use";
    CHECK(!strcmp(type(&root, "start", NULL), "httpd: not started: the port is in use\n"));
    CHECK(failed);
    CHECK_EQ(changes, 0);
    start_why = NULL;
    CHECK(!strcmp(type(&root, "start", NULL), "httpd: started, on port 80\n"));
    CHECK(running && !failed);
    CHECK_EQ(changes, 1);
    CHECK(!strcmp(type(&root, "start", NULL), "httpd: already running\n"));
    CHECK_EQ(changes, 1);
    CHECK(strstr(type(&alice, "stop", NULL), "needs root") != NULL);
    CHECK(running);
    CHECK(!strcmp(type(&root, "stop", NULL), "httpd: stopped\n"));
    CHECK(!running);
    CHECK_EQ(changes, 2);
    CHECK(strstr(type(&root, "restart", NULL), "usage:") != NULL);
    CHECK(failed);
    CHECK(strstr(type(&root, "start", "now"), "usage:") != NULL);
    CHECK(!running);
    CHECK(strstr(type(&root, "check", NULL), "usage:") != NULL);
}

TEST(on_and_off) {
    changes = 0;
    CHECK(strstr(type(&alice, "on", NULL), "needs root") != NULL);
    CHECK(failed && !running && !boot && !saves);
    CHECK(!strcmp(type(&root, "on", NULL), "httpd: on, on port 80\n"));
    CHECK(!failed && running && boot);
    CHECK(saves == 1 && changes == 1);
    CHECK(strstr(type(&alice, NULL, NULL), "; starts at boot\n") != NULL);
    CHECK(strstr(type(&alice, "off", NULL), "needs root") != NULL);
    CHECK(running && boot && saves == 1);
    // `stop` and `start` are for now only.
    type(&root, "stop", NULL);
    CHECK(!running && boot);
    CHECK(!strcmp(type(&alice, NULL, NULL), "not running, starts at boot\n"));
    type(&root, "start", NULL);
    CHECK(running && saves == 1);
    CHECK(!strcmp(type(&root, "on", NULL), "httpd: on, on port 80\n"));    // running already
    CHECK(running && !failed);
    CHECK(!strcmp(type(&root, "off", NULL), "httpd: off\n"));
    CHECK(!failed && !running && !boot && saves == 3);
    CHECK(strstr(type(&root, "on", "now"), "usage:") != NULL);
    CHECK(!boot && saves == 3);
    // It can't start now: the setting is kept for the next boot.
    start_why = "the Wi-Fi chip isn't working";
    CHECK(!strcmp(type(&root, "on", NULL),
                  "httpd: on, but not started now: the Wi-Fi chip isn't working\n"));
    CHECK(failed && !running && boot);
    start_why = NULL;
    // Not saved: `off` stops it all the same, `on` changes nothing.
    running = true;
    save_why = "no room";
    CHECK(!strcmp(type(&root, "off", NULL),
                  "httpd: not saved: no room\nhttpd: stopped until the next boot\n"));
    CHECK(failed && !running && boot);
    boot = false;
    CHECK(!strcmp(type(&root, "on", NULL), "httpd: not saved: no room\n"));
    CHECK(failed && !running && !boot);
    save_why = NULL;
    unknown = true;
    CHECK(!strcmp(type(&alice, NULL, NULL),
                  "not running, start at boot unknown (dmesg says why)\n"));
    unknown = false;
}

TEST(status) {
    running = true;
    st = (httpd_status_t){.open = 1, .waiting = 2, .turned_away = 3,
                          .since = {.requests = 10, .ok = 4, .redirected = 1, .refused = 3,
                                    .unavailable = 2, .cut = 5, .bytes = 5000000000u}};
    CHECK(!strcmp(type(&alice, NULL, NULL),
                  "running on port 80, 1 connection open, 2 waiting; doesn't start at boot\n"
                  "rules: /var/conf/httpd.conf\n"
                  "directory listings: off\n"
                  "requests: 10 (4 sent, 1 redirected, 3 refused, 2 unavailable)\n"
                  "sent: 5000000000 bytes of files and listings\n"
                  "connections cut short: 5, turned away: 3\n"));
    st.rules = HTTPD_FROM_DEFAULTS;
    CHECK(strstr(type(&alice, NULL, NULL), "rules: the defaults (no /var/conf/httpd.conf)\n"));
    st.rules = HTTPD_FROM_NOTHING_YET;
    CHECK(strstr(type(&alice, NULL, NULL), "rules: the defaults, until the card can be read\n"));
    running = false;
}

TEST(reload) {
    changes = 0;
    CHECK(strstr(type(&alice, "reload", NULL), "needs root") != NULL);
    CHECK(strstr(type(&root, "reload", NULL), "not running") != NULL);
    CHECK(!reloads && !failed);
    running = true;
    st.rules = HTTPD_FROM_FILE;
    CHECK(!strcmp(type(&root, "reload", NULL), "httpd: rules reloaded\n"));
    CHECK(!failed && reloads == 1 && changes == 1);
    st.rules = HTTPD_FROM_DEFAULTS;
    CHECK(strstr(type(&root, "reload", NULL), "the defaults hold") != NULL);
    reload_why = "line 3: no";
    CHECK(!strcmp(type(&root, "reload", NULL),
                  "httpd: not reloaded, the rules are as before: line 3: no\n"));
    CHECK(failed && changes == 2);
    reload_why = NULL;
    CHECK(strstr(type(&root, "reload", "x"), "usage:") != NULL);
    running = false;
}

// `check` goes by the rules in force, or by the file a start would read.
TEST(check_with_rules) {
    unsigned line;
    card_new();
    card_dir("/var/conf", 0, 0755);
    card_file("/var/conf/httpd.conf", "gzip on\ntype .json a/b\n", 0, 0600);
    card_file("/home/alice/public_html/vlm.json.gz", "gz", ALICE_UID, 0644);
    CHECK(!strcmp(type(&alice, "check", "/~alice/vlm.json"),
                  "served: /home/alice/public_html/vlm.json.gz (2 bytes, a/b)\n"
                  "(to browsers that take gzip; to others the file without .gz)\n"));
    card_own("/home/alice/public_html/vlm.json.gz", ALICE_UID, 0600);
    CHECK(!strcmp(type(&alice, "check", "/~alice/vlm.json"),
                  "served: /home/alice/public_html/vlm.json (7 bytes, a/b)\n"
                  "(not its .gz copy: others can't read it, so it isn't published)\n"));
    CHECK(!failed);
    running = true;                                     // the server hasn't read that file
    CHECK(!strcmp(type(&alice, "check", "/~alice/vlm.json"),
                  "served: /home/alice/public_html/vlm.json (7 bytes, application/json)\n"));
    CHECK(!httpd_conf_parse("userdir www", 11, &rules, &line));
    CHECK(strstr(type(&alice, "check", "/~alice/vlm.json"), "not served: /home/alice/www: ") == out);
    rules = httpd_conf_defaults;
    running = false;
    card_file("/var/conf/httpd.conf", "gzip on\nx\n", 0, 0600);
    CHECK(strstr(type(&alice, "check", "/~alice/vlm.json"),
                 "httpd: it won't start: /var/conf/httpd.conf line 2: ") == out);
    CHECK(failed);
    stop_at = 2;
    card_file("/var/conf/httpd.conf", "gzip on\n", 0, 0600);
    CHECK(!strcmp(type(&alice, "check", "/~alice/vlm.json"), ""));
    stop_at = 0;
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
}

TEST(check_a_listing) {
    unsigned line;
    card_new();
    running = true;
    CHECK(!strcmp(type(&alice, "check", "/~alice/plots/"),
                  "not served: /home/alice/public_html/plots/index.html: no such file\n"
                  "(directory listings are off: man httpd)\n"));
    CHECK(failed);
    CHECK(!strstr(type(&alice, "check", "/~alice/plots/x"), "listings"));
    CHECK(!strstr(type(&alice, "check", "/~alice/none/"), "listings"));
    CHECK(!httpd_conf_parse("listings on", 11, &rules, &line));
    CHECK(strstr(type(&alice, NULL, NULL), "directory listings: on\n") != NULL);
    CHECK(!strcmp(type(&alice, "check", "/~alice/plots/"),
                  "listed: /home/alice/public_html/plots has no index.html\n"));
    CHECK(!failed);
    card_own("/home/alice/public_html/plots", ALICE_UID, 0711);
    CHECK(strstr(type(&alice, "check", "/~alice/plots/"), "so it isn't listed\n") != NULL);
    card_own("/home/alice/public_html/plots", ALICE_UID, 0755);
    card_file("/home/alice/public_html/plots/index.html", "x", ALICE_UID, 0600);
    CHECK(strstr(type(&alice, "check", "/~alice/plots/"), "index.html: others can't read it") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
    rules = httpd_conf_defaults;
    running = false;
}

TEST(check) {
    card_new();
    CHECK(!strcmp(type(&alice, "check", "/~alice/vlm.json"),
                  "served: /home/alice/public_html/vlm.json (7 bytes, application/json)\n"));
    CHECK(!failed);
    CHECK(strstr(type(&alice, "check", "/~alice"), "redirected: ") == out);
    card_own("/home/alice/public_html/plots", ALICE_UID, 0775);
    CHECK(!strcmp(type(&alice, "check", "/~alice/plots/a.txt"),
                  "not served: /home/alice/public_html/plots: group or others can write it\n"));
    CHECK(failed);
    card_own("/home/alice/public_html/vlm.json", ALICE_UID, 0600);
    CHECK(strstr(type(&alice, "check", "/~alice/vlm.json"), "isn't published") != NULL);
    CHECK(strstr(type(&alice, "check", "/~alice/.ssh"), "leading '.'") != NULL);
    CHECK(strstr(type(&alice, "check", "vlm.json"), "first '/'") != NULL);
    // Another user's pages, the system's, and a shell with no user: refused before any look.
    CHECK(strstr(type(&alice, "check", "/~bob/"), "your own pages") != NULL);
    CHECK(strstr(type(&alice, "check", "/~root/"), "your own pages") != NULL);
    CHECK(strstr(type(&alice, "check", "/"), "your own pages") != NULL);
    CHECK(strstr(type(&nobody, "check", "/"), "your own pages") != NULL);
    CHECK(strstr(type(&root, "check", "/"), "served: /var/www/index.html") == out);
    CHECK(strstr(type(&root, "check", "/~carol/"), "not served: no such user") == out);
    // A job of a step for each name; Ctrl-C ends it without a word.
    card_own("/home/alice/public_html/plots", ALICE_UID, 0755);
    CHECK(strstr(type(&alice, "check", "/~alice/plots/a.txt"), "served: ") == out);
    CHECK_EQ(steps, 4);
    stop_at = 2;
    CHECK(!strcmp(type(&alice, "check", "/~alice/plots/a.txt"), ""));
    stop_at = 0;
    fs_unmount();
    CHECK(strstr(type(&root, "check", "/"), "not served: ") == out);
}

TEST_MAIN(
    rules = httpd_conf_defaults;
    RUN(start_and_stop);
    RUN(on_and_off);
    RUN(status);
    RUN(reload);
    RUN(check);
    RUN(check_with_rules);
    RUN(check_a_listing);
)
