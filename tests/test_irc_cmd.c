// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_cmd.c: the `irc` command over a scripted connection: its arguments, the password's
// question, the screen from connecting to leaving, the list of conversations over it, how it
// fails, and that it closes with the SSH session and gives everything back. The client, the
// full-screen host and the list are real; the terminal is termemu.h's.

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "edit/fsterm.h"
#include "irc/irc_cmd.h"
#include "irc/irc_setup.h"
#include "irc/irc_store.h"
#include "shell/keys.h"
#include "time/timesync.h"
#include "tls/tls.h"

#include "termemu.h"
#include "test.h"

#define CTRL(c) ((c) & 0x1f)

// --- the shell ---------------------------------------------------------------------------------------

static char out[4096];
static bool cmd_failed, piped;
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    int w = vsnprintf(out + n, sizeof(out) - n, fmt, ap);
    CHECK(w < 256);                                 // one call's most on the board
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
void shell_job_failed(shell_t *sh) { (void)sh; cmd_failed = true; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return piped; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    strcat(out, prompt);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
}
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}
static uint64_t now_us = 1000000, wait_until;
uint64_t shell_now_us(void) { return now_us; }
void shell_job_wait_until(shell_t *sh, uint64_t at) { (void)sh; wait_until = at; }
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    (void)on;
    shell_job_wait_until(sh, at_us);
}

void fsterm_enter(shell_t *sh, fsterm_t *t) { (void)sh; (void)t; }
void fsterm_ask_size(fsterm_t *t) { (void)t; }
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    (void)sh; (void)t; (void)scr; (void)key;
    return false;
}
bool fsterm_resized(fsterm_t *t, int key) { (void)t; (void)key; return false; }
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t; (void)key; (void)rows; (void)cols;
    return false;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t; (void)log_waiting;
    return true;
}
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) {
    (void)sh; (void)t;
    static char b[65536];
    while (!screen_drawn(scr)) {
        size_t n = screen_draw(scr, b, sizeof(b));
        CHECK(n > 0);
        t_feed(b, n);
    }
}
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }

size_t heap_free(void) { return (size_t)512 * 1024; }
void keyprov_wipe(void *p, size_t n) { explicit_bzero(p, n); }
static bool clock_set;
bool timesync_clock_set(void) { return clock_set; }

// --- the saved settings (tests/test_irc_setup.c) -----------------------------------------------------

static irc_conf_t saved;
static bool have_saved, opens;
static const char *load_err;
static char setups[32];
const char *irc_store_load(shell_t *sh, irc_conf_t *c, bool *found) {
    (void)sh;
    *c = saved;
    *found = have_saved;
    return load_err;
}
bool irc_store_open(const irc_conf_t *c, char *o) {
    CHECK(c->user[0]);
    strcpy(o, opens ? "secret pw" : "");
    return opens;
}
void irc_setup(shell_t *sh) { (void)sh; strcat(setups, "setup "); }
void irc_show(shell_t *sh) { (void)sh; strcat(setups, "show "); }
void irc_forget(shell_t *sh) { (void)sh; strcat(setups, "forget "); }

// --- the connection ----------------------------------------------------------------------------------

struct tls_conn {
    bool plain;
};
static struct tls_conn conn;
static tls_state_t st;
static tls_stats_t stats;
static bool no_conn;
static int opened;
static char where[200], tls_err[100], in[4096], sent[4096];

static tls_conn_t *open_to(const char *host, unsigned port, bool plain) {
    CHECK_EQ(opened, 0);
    snprintf(where, sizeof(where), "%s:%u%s", host, port, plain ? " plain" : "");
    if (no_conn)
        return NULL;
    conn.plain = plain;
    opened++;
    return &conn;
}
tls_conn_t *tls_open(const char *host, uint16_t port, const char *alpn, uint32_t ms,
                     tls_use_t use) {
    CHECK(!alpn && ms && use == TLS_USER);
    return open_to(host, port, false);
}
tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o, uint32_t ms,
                           tls_use_t use) {
    CHECK(!o && ms && use == TLS_USER);
    return open_to(host, port, true);
}
tls_state_t tls_poll(tls_conn_t *c) { CHECK(c == &conn && opened); return st; }
int tls_read(tls_conn_t *c, void *buf, size_t len) {
    CHECK(c == &conn && opened);
    size_t n = strlen(in) < len ? strlen(in) : len;
    if (!n)
        return st == TLS_READY ? 0 : -1;
    memcpy(buf, in, n);
    memmove(in, in + n, strlen(in + n) + 1);
    return (int)n;
}
int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    CHECK(c == &conn && opened);
    size_t at = strlen(sent);
    CHECK(at + len < sizeof(sent));
    memcpy(sent + at, buf, len);
    sent[at + len] = '\0';
    return (int)len;
}
void tls_close(tls_conn_t *c) {
    if (c)
        opened--;
}
const char *tls_error(const tls_conn_t *c) { CHECK(c == &conn && opened); return tls_err; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { CHECK(c == &conn && opened); return &stats; }

// --- driving it --------------------------------------------------------------------------------------

static shell_io_t io = {.name = "ssh0"};
static shell_t sh = {.io = &io, .login_uid = 1000, .login_user = "alice"};
static shell_t sh2 = {.io = &io, .login_uid = 1001, .login_user = "bob"};

static void command_on(shell_t *s, const char *line) {
    static char copy[600];
    char *argv[12];
    int argc = 0;
    snprintf(copy, sizeof(copy), "%s", line);
    for (char *w = strtok(copy, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out[0] = '\0';
    cmd_failed = false;
    irc_commands[0].runv(s, argc, argv);
}
static void command(const char *line) { command_on(&sh, line); }

static void passes(int n) {
    for (; n && job; n--) {
        now_us += 60000;
        if (!job(&sh, job_arg, false))
            job = NULL;
    }
}
static void key(int k) {
    CHECK(job != NULL);
    if (job)
        job_key(&sh, k, job_arg);
}
static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
    passes(6);
}
static void server(const char *text) {
    CHECK(strlen(in) + strlen(text) < sizeof(in));
    strcat(in, text);
    passes(8);
}
static void fresh(void) {
    CHECK(!job);
    in[0] = sent[0] = '\0';
    st = TLS_CONNECTING;
    memset(&stats, 0, sizeof(stats));
    t_reset(24, 80);
}
static bool shown(const char *what) {
    for (int r = 0; r < 24; r++)
        if (strstr(t_line(r), what))
            return true;
    return false;
}
// Over, with nothing kept.
static void ended(void) {
    CHECK(!job);
    CHECK_EQ(opened, 0);
    CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}
static void logged_in(void) {
    fresh();
    command("irc -n me irc.example");
    passes(3);
    st = TLS_READY;
    server(":irc 001 me :Welcome\r\n");
    CHECK(shown("logged in"));
}

TEST(what_it_takes) {
    static const char *const bad[] = {
        "irc", "irc irc.example", "irc setup now", "irc -n me", "irc -n 1x irc.example", "irc -n me a b",
        "irc -x -n me a", "irc -n me a:0", "irc -p -u alice -n me a", "irc -u", "irc -n me a -p"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        command(bad[i]);
        CHECK(cmd_failed);
        CHECK(!job);
        CHECK(!strncmp(out, "irc: ", 5) || !strncmp(out, "usage: irc ", 11));
        ended();
    }
    piped = true;
    command("irc -n me a");
    CHECK(cmd_failed && strstr(out, "piped"));
    piped = false;
}

TEST(from_connecting_to_leaving) {
    fresh();
    command("irc -n me irc.example");
    CHECK(!strcmp(where, "irc.example:6697"));
    passes(3);
    CHECK(shown("connecting"));
    CHECK(shown("me on irc.example"));
    st = TLS_READY;
    passes(4);
    CHECK(!strcmp(sent, "NICK me\r\nUSER me 0 * me\r\n"));
    CHECK(shown("logging in"));
    server(":irc 001 me :Welcome\r\n");
    CHECK(shown("-!- logged in: /join #channel, /help"));
    CHECK(!shown("logging in"));
    // Quiet: it looks again in a while, not at once.
    passes(4);
    CHECK_EQ(wait_until - now_us, 50000);
    sent[0] = '\0';
    type("/join #sos\r");
    CHECK(!strcmp(sent, "JOIN #sos\r\n"));
    server(":me!u@h JOIN #sos\r\n:ann!u@h PRIVMSG #sos :hi there\r\n");
    CHECK(shown("#sos <ann> hi there"));
    CHECK(shown("#sos | me on irc.example"));
    type("good night");
    CHECK(shown("> good night"));
    key('\r');
    passes(4);
    CHECK(strstr(sent, "PRIVMSG #sos :good night\r\n") != NULL);
    CHECK(!strcmp(t_line(23), ">"));
    type("/quit bye\r");
    CHECK(strstr(sent, "QUIT bye\r\n") != NULL);
    CHECK(shown("leaving"));
    st = TLS_CLOSED;
    passes(4);
    ended();
    CHECK(!cmd_failed);
    CHECK(!strcmp(out, ""));
}

TEST(the_conversations_go_over_a_live_connection) {
    logged_in();
    key(CTRL('O'));
    passes(3);
    CHECK(shown("none yet"));
    server("PING x\r\n");                           // answered under the list
    CHECK(strstr(sent, "PONG x\r\n") != NULL);
    server(":me!u@h JOIN #a\r\n:me!u@h JOIN #b\r\n:x!u@h PRIVMSG #a :one\r\n");
    CHECK(shown("#a"));
    CHECK(shown("1 new"));
    key(KEY_HOME);
    key('\r');
    passes(4);
    CHECK(shown("#a | me on"));
    CHECK(shown("#a <x> one"));
    key(CTRL('N'));
    passes(4);
    CHECK(shown("#b | me on"));
    // The connection goes while the list is up: the user reads on.
    type("/channels\r");
    CHECK(shown("conversations"));
    server("ERROR :restart\r\n");
    key('q');
    passes(4);
    CHECK(shown("the server closed the connection: restart"));
    CHECK(shown("disconnected"));
    CHECK_EQ(opened, 0);
    type("hello\r");
    CHECK(shown("not connected"));
    CHECK(shown("> hello"));
    key(CTRL('Q'));
    passes(2);
    ended();
    CHECK(!cmd_failed);
}

TEST(a_password) {
    fresh();
    command("irc -u alice -n me irc.example:7000");
    CHECK(!strcmp(out, "IRC password for alice on irc.example:7000: "));
    CHECK(sh.ask.secret);
    CHECK(!job);
    char pw[] = "secret pw";
    sh.ask.fn(&sh, pw, sh.ask.arg);
    CHECK_EQ(pw[0], 0);
    CHECK(!strcmp(where, "irc.example:7000"));
    st = TLS_READY;
    passes(4);
    server(":irc CAP * LS :sasl=PLAIN\r\n:irc CAP * ACK :sasl\r\nAUTHENTICATE +\r\n");
    CHECK(strstr(sent, "AUTHENTICATE AGFsaWNlAHNlY3JldCBwdw==\r\n") != NULL);
    server(":irc 904 me :SASL authentication failed\r\n");
    ended();
    CHECK(cmd_failed);
    CHECK(strstr(out, "irc: irc.example:7000: the login name or password was refused: "
                      "SASL authentication failed\n") != NULL);
    // Cancelled, empty, too long.
    command("irc -u alice -n me a");
    sh.ask.fn(&sh, NULL, sh.ask.arg);
    CHECK(strstr(out, "cancelled") != NULL);
    command("irc -u alice -n me a");
    char none[] = "";
    sh.ask.fn(&sh, none, sh.ask.arg);
    CHECK(cmd_failed);
    char big[300];
    memset(big, 'x', sizeof(big));
    big[299] = '\0';
    command("irc -u alice -n me a");
    sh.ask.fn(&sh, big, sh.ask.arg);
    CHECK(cmd_failed);
    ended();
}

TEST(as_set_up) {
    command("irc setup");
    command("irc show");
    command("irc forget");
    CHECK(!strcmp(setups, "setup show forget "));
    command("irc");
    CHECK(cmd_failed && strstr(out, "not set up ('irc setup'"));
    load_err = "not a version 1 settings file";
    command("irc");
    CHECK(cmd_failed && strstr(out, load_err));
    load_err = NULL;
    fresh();
    have_saved = true;
    saved = (irc_conf_t){.host = "irc.saved", .port = 6697, .nick = "me"};
    command("irc");
    CHECK(!strcmp(where, "irc.saved:6697"));
    CHECK(!strcmp(out, ""));
    passes(2);
    key(CTRL('C'));
    passes(2);
    ended();
    // With an account: the saved password, or a question when it doesn't open.
    strcpy(saved.user, "alice");
    saved.sealed_len = 40;
    opens = true;
    fresh();
    command("irc");
    st = TLS_READY;
    passes(4);
    server(":irc CAP * LS :sasl\r\n:irc CAP * ACK :sasl\r\nAUTHENTICATE +\r\n");
    CHECK(strstr(sent, "AUTHENTICATE AGFsaWNlAHNlY3JldCBwdw==\r\n") != NULL);
    key(CTRL('C'));
    passes(2);
    ended();
    opens = false;
    fresh();
    command("irc");
    CHECK(strstr(out, "doesn't open any more") &&
          strstr(out, "IRC password for alice on irc.saved:6697: "));
    CHECK(!job);
    sh.ask.fn(&sh, NULL, sh.ask.arg);
    ended();
}

TEST(how_it_fails) {
    fresh();
    no_conn = true;
    command("irc -n me irc.example");
    CHECK(cmd_failed && strstr(out, "out of memory"));
    no_conn = false;
    ended();
    st = TLS_FAILED;                                // refused at once: no screen
    strcpy(tls_err, "not enough free memory");
    command("irc -p -n me irc.example");
    CHECK(!strcmp(where, "irc.example:6667 plain"));
    CHECK(cmd_failed);
    CHECK(!strcmp(out, "irc: irc.example:6667: not enough free memory\n"));
    ended();
    st = TLS_HANDSHAKE;
    command("irc -n me irc.example");
    passes(3);
    CHECK(job != NULL);
    st = TLS_FAILED;
    strcpy(tls_err, "certificate not trusted");
    stats.untrusted = true;
    strcpy(stats.untrusted_issuer, "/O=Some\x1b[2J CA");
    passes(3);
    ended();
    CHECK(cmd_failed);
    CHECK(!strcmp(out, "irc: irc.example:6697: certificate not trusted\n"
                       "irc: no trusted root for /O=Some.[2J CA\n"
                       "irc: to trust its root, run 'tls roots add irc.example:6697' as root "
                       "(man tls)\n"));
    // Left before it was connected.
    fresh();
    command("irc -n me irc.example");
    passes(2);
    key(CTRL('C'));
    passes(2);
    ended();
    CHECK(!cmd_failed);
}

TEST(quit_leaves_whatever_the_connection_does) {
    // Looking for the server, connecting, and logging in.
    static const tls_state_t early[] = {TLS_RESOLVING, TLS_CONNECTING, TLS_HANDSHAKE, TLS_READY};
    for (size_t i = 0; i < sizeof(early) / sizeof(early[0]); i++) {
        fresh();
        command("irc -n me irc.example");
        st = early[i];
        passes(3);
        type("/quit\r");
        ended();
        CHECK(!strstr(sent, "QUIT"));
        CHECK(st == TLS_READY || !sent[0]);
        CHECK(!cmd_failed);
    }
    // Disconnected.
    logged_in();
    server("ERROR :restart\r\n");
    CHECK(shown("disconnected"));
    type("/quit so long\r");
    ended();
    CHECK(!strstr(sent, "QUIT"));
    CHECK(!cmd_failed);
    // Connected, to a server that doesn't close: 2 s.
    logged_in();
    type("/quit\r");
    type("/quit\r");
    CHECK(shown("leaving"));
    CHECK(job != NULL);
    now_us += 2000000;
    passes(3);
    ended();
}

TEST(a_line_being_typed_stays_where_it_was_meant_for) {
    logged_in();
    type("/query bob\r");
    type("/join #a\r");
    type("for b");
    server(":me!u@h JOIN #a\r\n");
    CHECK(shown("bob | me on"));
    type("ob\r");
    CHECK(strstr(sent, "PRIVMSG bob :for bob\r\n") != NULL);
    CHECK(!strstr(sent, "PRIVMSG #a"));
    type("/part #a\r");
    type("/join #a\r");
    server(":me!u@h JOIN #a\r\n");
    CHECK(shown("#a | me on"));
    key(CTRL('C'));
    st = TLS_CLOSED;
    passes(4);
    ended();
}

// Every allocation of its own that fails gives back the others.
static unsigned alloc_fails;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (alloc_fails && !--alloc_fails)
        return NULL;
    return __real_heap_zalloc_in(tag, cls, n);
}

TEST(out_of_memory) {
    unsigned n = 1;
    for (; n < 20; n++) {
        fresh();
        alloc_fails = n;
        command("irc -n me irc.example");
        bool failed = alloc_fails == 0;
        alloc_fails = 0;
        if (!failed)
            break;
        if (job)                                    // the host's own: it says so itself
            passes(3);
        ended();
        CHECK(strstr(out, "memory") != NULL);
    }
    CHECK(n > 3 && n < 20);
    key(CTRL('C'));
    passes(2);
    ended();
}

TEST(it_ends_with_its_session) {
    logged_in();
    command_on(&sh2, "irc -n you irc.example");     // one at a time
    CHECK(cmd_failed && strstr(out, "another session"));
    out[0] = '\0';
    cmd_failed = false;
    io.detached = true;
    passes(3);
    io.detached = false;
    ended();
    CHECK(!strcmp(out, ""));
    // Under the list too.
    logged_in();
    key(CTRL('O'));
    passes(2);
    io.detached = true;
    passes(4);
    io.detached = false;
    ended();
    // The shell itself goes.
    logged_in();
    key(CTRL('O'));
    passes(2);
    CHECK(!job(&sh, job_arg, true));
    job = NULL;
    ended();
}

TEST(the_time_is_shown_once_the_clock_is_set) {
    clock_set = true;
    logged_in();
    clock_set = false;
    CHECK(t_line(0)[2] == ':' && !strcmp(t_line(0) + 5, " -!- Welcome"));
    key(CTRL('X'));
    passes(2);
    key(CTRL('X'));                                 // twice: not waiting for the server
    passes(2);
    ended();
}

TEST(a_flood_leaves_the_typed_line_alone) {
    logged_in();
    server(":me!u@h JOIN #a\r\n");
    for (int i = 0; i < 300; i++) {
        strcpy(in, ":x!u@h PRIVMSG #a :spam spam spam spam\r\n"
                   ":x!u@h PRIVMSG #a :spam spam spam spam\r\n");
        key('a' + i % 26);
        passes(1);
        if (i == 25)
            CHECK(shown("> abcdefghijklmnopqrstuvwxyz"));
    }
    CHECK(shown("spam"));
    key(CTRL('Q'));
    st = TLS_CLOSED;
    passes(4);
    ended();
}

TEST_MAIN(
    RUN(what_it_takes);
    RUN(from_connecting_to_leaving);
    RUN(the_conversations_go_over_a_live_connection);
    RUN(a_password);
    RUN(as_set_up);
    RUN(how_it_fails);
    RUN(quit_leaves_whatever_the_connection_does);
    RUN(a_line_being_typed_stays_where_it_was_meant_for);
    RUN(out_of_memory);
    RUN(it_ends_with_its_session);
    RUN(the_time_is_shown_once_the_clock_is_set);
    RUN(a_flood_leaves_the_typed_line_alone);
)
