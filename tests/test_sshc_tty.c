// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An interactive SSH session's job (src/ssh/sshc_shell.c, sshc_term.c) in the real shell
// (shell_core.c), detached and attached (src/ssh/detach.c) and behind the console's lock
// (src/shell/console_hold.c). The connection is made up: what the server sends, whether it takes
// anything, and whether it is still there.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "pico/stdlib.h"
#include "shell/complete.h"
#include "shell/console_hold.h"
#include "shell/login.h"
#include "shell/shell.h"
#include "ssh/detach.h"
#include "ssh/sshc_shell.h"
#include "stub_hostname.h"
#include "termsim.h"
#include "test.h"

// --- the board -------------------------------------------------------------------------------------

static uint64_t now_us = 1000000;
uint64_t time_us_64(void) { return now_us; }
uint64_t shell_now_us(void) { return now_us; }
size_t heap_free(void) { return 1u << 30; }
const char *settings_may_save(void) { return NULL; }
void keyprov_wipe(void *p, size_t n) { memset(p, 0, n); }
bool login_gate(shell_t *s, const char *cmd) { (void)s; (void)cmd; return false; }
const shell_cmd_t *const *shell_command_tables(const shell_t *sh) { (void)sh; return NULL; }
complete_dir_t shell_list_dir(shell_t *s, const char *dir, complete_entry_fn fn, void *arg) {
    (void)s; (void)dir; (void)fn; (void)arg;
    return COMPLETE_DIR_NONE;
}
void shell_page(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)len;
    heap_release(HEAP_EDIT, text);
}
bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)text; (void)len;
    return false;
}
static int commands;
bool shell_execute(shell_t *sh, int argc, char **argv) {
    (void)argc;
    if (!strcmp(argv[0], "ssh"))
        sshc_shell(sh, &(sshc_target_t){.host = "nas", .port = 22});
    else
        commands++;
    return true;
}

// --- the connection ----------------------------------------------------------------------------------

struct sshc {
    sshc_state_t state;
    const char *output;                 // still to come from the server
    size_t taken;                       // and what of it waits here, up to the window
    bool gone;                          // the server; found out by reading or writing only
    bool deaf;                          // it takes nothing
    char sent[4096];
    size_t sent_len;
    unsigned cols, rows, sizes, redraws;
    int pumps;
    uint64_t data_us;                   // when data last came or went
};
#define WINDOW 1000

static sshc_t conn;
static bool open_now;
static sshc_start_t start;

static void arrive(sshc_t *c) {
    size_t n = c->output ? strlen(c->output) : 0, had = c->taken;
    c->taken = n < WINDOW ? n : WINDOW;
    if (c->taken > had)
        c->data_us = now_us;
    if (c->gone)
        c->state = SSHC_FAILED;
}
sshc_state_t sshc_poll(sshc_t *c) { return c->state; }
size_t sshc_read(sshc_t *c, void *buf, size_t len, bool *err) {
    *err = false;
    if (c->state != SSHC_READY)
        return 0;
    if (!c->taken)
        arrive(c);
    size_t n = c->taken < len ? c->taken : len;
    if (n)
        memcpy(buf, c->output, n);
    c->output += n;
    c->taken -= n;
    return n;
}
uint64_t sshc_quiet_us(const sshc_t *c) { return c->taken < WINDOW ? c->data_us : 0; }
void sshc_pump(sshc_t *c) {
    c->pumps++;
    if (c->state == SSHC_READY)
        arrive(c);
}
size_t sshc_write(sshc_t *c, const void *buf, size_t len) {
    if (c->state != SSHC_READY || c->deaf)
        return 0;
    CHECK(c->sent_len + len < sizeof(c->sent));
    if (len)
        memcpy(c->sent + c->sent_len, buf, len);
    c->sent[c->sent_len += len] = '\0';
    return len;
}
void sshc_resize(sshc_t *c, unsigned cols, unsigned rows, bool redraw) {
    c->cols = cols;
    c->rows = rows;
    c->sizes++;
    c->redraws += redraw;
}
const char *sshc_error(const sshc_t *c) { (void)c; return "the connection was lost"; }

bool sshc_run_can_ask(shell_t *sh) { (void)sh; return true; }
bool sshc_run_size(shell_t *sh, unsigned *cols, unsigned *rows) {
    int w = sh->io->columns ? sh->io->columns(sh->ctx) : 0, h = sh->io->rows ? sh->io->rows(sh->ctx) : 0;
    *cols = w > 0 ? (unsigned)w : 80;
    *rows = h > 0 ? (unsigned)h : 24;
    return w > 0 && h > 0;
}
void sshc_run_wait(shell_t *sh, const sshc_t *c) {
    (void)c;
    shell_job_wait_event(sh, WAKE_NET, now_us + 500000);
}
static int idle_ends;
void sshc_run_idle(shell_t *sh) {
    idle_ends++;
    shell_eprintf(sh, "ssh: closed: idle\n");
}
static bool ended_by_root;
static bool closed(void) {
    open_now = false;
    start.done(start.arg);
    return false;
}
static bool step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return closed();
    if (ended_by_root) {                // as sshc_run.c's step() does
        start.ended(sh, start.arg);
        closed();
        shell_eprintf(sh, "ssh: closed: root ended this connection\n");
        return false;
    }
    return start.work(sh, &conn, sshc_poll(&conn), start.arg) || closed();
}
static void on_key(shell_t *sh, int key, void *arg) {
    (void)arg;
    start.key(sh, key, start.arg);
}
bool sshc_run(shell_t *sh, const sshc_start_t *s) {
    start = *s;
    open_now = true;
    shell_run_bytes(sh, step, on_key, NULL);
    return true;
}

// --- terminals ---------------------------------------------------------------------------------------

typedef struct {
    char in[8192], out[32768];
    size_t in_len, at, out_len;
    int space, cols, rows;
} fake_t;

static int f_read(void *ctx, char *buf, int len) {
    fake_t *f = ctx;
    size_t n = f->in_len - f->at;
    n = n < (size_t)len ? n : (size_t)len;
    memcpy(buf, f->in + f->at, n);
    f->at += n;
    return (int)n;
}
static void f_write(void *ctx, const char *s, int len) {
    fake_t *f = ctx;
    CHECK(f->out_len + (size_t)len < sizeof(f->out));
    if (f->out_len + (size_t)len >= sizeof(f->out))
        return;
    memcpy(f->out + f->out_len, s, (size_t)len);
    f->out[f->out_len += (size_t)len] = '\0';
}
static int f_space(void *ctx) { return ((fake_t *)ctx)->space; }
static int f_cols(void *ctx) { return ((fake_t *)ctx)->cols; }
static int f_rows(void *ctx) { return ((fake_t *)ctx)->rows; }
static void f_logout(void *ctx) { (void)ctx; }

static const shell_io_t ssh_io = {.name = "ssh", .read = f_read, .write = f_write, .crlf = true,
                                  .logout = f_logout, .write_space = f_space, .columns = f_cols,
                                  .rows = f_rows};
static const shell_io_t console_io = {.name = "console", .read = f_read, .write = f_write,
                                      .logout = f_logout, .write_space = f_space, .console = true};

static fake_t a, b;                     // one terminal, and another

static void type(fake_t *f, const char *s) {
    size_t n = strlen(s);
    if (f->at == f->in_len)
        f->at = f->in_len = 0;
    CHECK(f->in_len + n <= sizeof(f->in));
    memcpy(f->in + f->in_len, s, n);
    f->in_len += n;
}

static void clear(fake_t *f) {
    f->out_len = 0;
    f->out[0] = '\0';
}

static void setup(void) {
    a = (fake_t){.space = 4096, .cols = 100, .rows = 30};
    b = (fake_t){.space = 4096, .cols = 70, .rows = 20};
    conn = (sshc_t){.state = SSHC_READY, .data_us = now_us};
    commands = idle_ends = 0;
}

static bool ssh_ended;
static void free_shell(ssh_shell_t *s, const char *reason) {
    (void)reason;
    ssh_ended = true;
    shell_end(&s->sh);
    shell_forget(&s->sh);
    heap_release(HEAP_SHELL, s);
}

// A shell over SSH that runs `ssh nas`.
static ssh_shell_t *over_ssh(void) {
    setup();
    ssh_ended = false;
    detach_set_free(free_shell);
    ssh_shell_t *s = heap_zalloc(HEAP_SHELL, sizeof(*s));
    shell_init(&s->sh, &ssh_io, &a);
    type(&a, "ssh nas\r");
    shell_poll(&s->sh);
    shell_poll(&s->sh);
    CHECK(open_now);
    clear(&a);
    return s;
}

static bool any(uint16_t uid, const uint8_t *key, size_t len) {
    (void)uid; (void)key; (void)len;
    return true;
}

// --- the tests ----------------------------------------------------------------------------------------

TEST(a_detached_session_whose_server_is_gone_ends) {
    static char flood[5000];
    memset(flood, 'x', sizeof(flood) - 1);
    ssh_shell_t *s = over_ssh();
    a.space = 0;                                    // output waits when the connection drops
    conn.output = flood;
    shell_poll(&s->sh);
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    for (int i = 0; i < 100; i++) {
        now_us += 100000;
        detach_poll(now_us, any, NULL);
    }
    CHECK(open_now && shell_job_running(&s->sh));   // the server is there: it goes on
    CHECK(strlen(conn.output) > sizeof(flood) - 1000);
    conn.gone = true;
    for (int i = 0; i < 3; i++) {
        now_us += 1000000;
        detach_poll(now_us, any, NULL);
    }
    CHECK(!open_now && !shell_job_running(&s->sh));
    detach_attach(s, &ssh_io, &b, 0, now_us);
    CHECK(strstr(b.out, "ssh: the connection was lost") != NULL);
    CHECK(!strstr(b.out, "\x1b[?"));                // this terminal was never the session's
    free_shell(s, "");
}

#define MINUTE 60000000ull

static void detached_for(uint64_t us) {
    for (uint64_t end = now_us + us; now_us < end;) {
        now_us += 500000;
        detach_poll(now_us, any, NULL);
    }
}

TEST(a_detached_session_ends_once_it_is_idle) {
    ssh_shell_t *s = over_ssh();
    for (int i = 0; i < 100; i++) {                 // with someone there it never does
        now_us += MINUTE;
        shell_poll(&s->sh);
    }
    CHECK(open_now);
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    detached_for((SSHC_IDLE_MIN - 1) * MINUTE);     // from here on, not from the last data
    CHECK(open_now);
    conn.output = "a line of a build";              // and from this on again
    detached_for(1 * MINUTE);
    conn.output = "a line of a build, and another";
    detached_for((SSHC_IDLE_MIN - 1) * MINUTE);
    CHECK(open_now && !idle_ends);
    detach_attach(s, &ssh_io, &b, 0, now_us);       // someone looks: it starts anew
    shell_poll(&s->sh);
    CHECK(detach_shell(s, now_us, &why));
    detached_for((SSHC_IDLE_MIN - 1) * MINUTE);
    CHECK(open_now);
    detached_for(2 * MINUTE);
    CHECK(!open_now && idle_ends == 1);
    clear(&b);
    detach_attach(s, &ssh_io, &b, 0, now_us);
    CHECK(strstr(b.out, "ssh: closed: idle") != NULL);
    free_shell(s, "");
}

TEST(a_detached_session_that_has_more_to_say_goes_on) {
    static char flood[5000];
    memset(flood, 'x', sizeof(flood) - 1);
    ssh_shell_t *s = over_ssh();
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    conn.output = flood;                            // more than the window
    detached_for(3 * SSHC_IDLE_MIN * MINUTE);
    CHECK(open_now && !idle_ends);
    detach_free_all("");
    CHECK(!open_now && ssh_ended);
}

TEST(a_terminal_that_stands_still_holds_it_for_a_minute) {
    ssh_shell_t *s = over_ssh();
    a.space = 0;
    conn.output = "more than fits";
    conn.gone = true;
    conn.taken = strlen(conn.output);               // it came before the server went
    for (int i = 0; i < 590; i++) {
        now_us += 100000;
        shell_poll(&s->sh);
    }
    CHECK(open_now && !conn.pumps);
    for (int i = 0; i < 20; i++) {
        now_us += 100000;
        shell_poll(&s->sh);
    }
    CHECK(!open_now);
    free_shell(s, "");
}

TEST(another_terminal_is_made_as_the_first_was) {
    ssh_shell_t *s = over_ssh();
    conn.output = "\x1b[?1049h\x1b[?1h\x1b=\x1b[?25l\x1b[?2004h";
    shell_poll(&s->sh);
    termsim_t first = {0}, other = {0};
    termsim_feed(&first, a.out, a.out_len);
    CHECK(first.alt && first.cursor_keys && first.hidden);
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    detach_poll(now_us, any, NULL);
    detach_attach(s, &ssh_io, &b, 0, now_us);
    shell_poll(&s->sh);
    termsim_feed(&other, b.out, b.out_len);
    CHECK(termsim_same_modes(&first, &other));
    CHECK(conn.cols == 70 && conn.rows == 20 && conn.redraws == 1);
    type(&b, "~.");                                 // and typing works there
    shell_poll(&s->sh);
    CHECK(!open_now);
    termsim_feed(&other, b.out, b.out_len);
    CHECK(termsim_clean(&other));
    free_shell(s, "");
}

TEST(a_server_that_takes_nothing_can_be_left) {
    ssh_shell_t *s = over_ssh();
    conn.deaf = true;
    char line[101];
    memset(line, 'k', 100);
    line[100] = '\0';
    for (int i = 0; i < 20; i++)
        type(&a, line);
    type(&a, "\r");
    shell_poll(&s->sh);
    CHECK(a.at < a.in_len && !strchr(a.out, '\a'));     // a paste waits a little for the server
    now_us += 1000000;
    conn.deaf = false;
    for (int i = 0; i < 10; i++)
        shell_poll(&s->sh);
    CHECK_EQ(conn.sent_len, 2001);                      // and is whole
    conn.deaf = true;
    for (int i = 0; i < 20; i++)
        type(&a, line);
    shell_poll(&s->sh);
    now_us += 2500000;
    shell_poll(&s->sh);
    CHECK_EQ(a.at, a.in_len);                           // nothing is left waiting
    CHECK(strchr(a.out, '\a') && strchr(a.out, '\a') == strrchr(a.out, '\a'));  // said, once
    CHECK(open_now);
    type(&a, "\r~.");
    shell_poll(&s->sh);
    CHECK(!open_now && !shell_job_running(&s->sh));
    free_shell(s, "");
}

TEST(what_was_typed_there_isnt_run_here) {
    for (int left = 0; left < 2; left++) {
        ssh_shell_t *s = over_ssh();
        if (left) {
            type(&a, "~.");
            shell_poll(&s->sh);
            type(&a, "reboot\r");                       // typed at our own prompt
        } else {
            conn.deaf = true;
            for (int i = 0; i < 200; i++)               // more than the session holds itself
                type(&a, "reboot\r");
            conn.state = SSHC_CLOSED;
        }
        for (int i = 0; i < 5; i++)
            shell_poll(&s->sh);
        CHECK(!open_now);
        CHECK(left || strstr(a.out, "the session has ended"));
        CHECK_EQ(commands, left);
        free_shell(s, "");
        commands = 0;
    }
}

static shell_t console;
static void at_console(void) {
    setup();
    memset(&console, 0, sizeof(console));
    shell_init(&console, &console_io, &a);
    console_hold_init(&console, &console_io, &a);
    type(&a, "ssh nas\r");
    shell_poll(&console);
    shell_poll(&console);
    CHECK(strstr(a.out, "\x1b[6n") != NULL);
    type(&a, "\x1b[50;132R");
    shell_poll(&console);
    CHECK(conn.cols == 132 && conn.rows == 50 && !conn.redraws);
}

TEST(the_consoles_lock_puts_the_terminal_back_and_the_session_goes_on) {
    at_console();
    conn.output = "\x1b[?1049h\x1b[2;40r\x1b[?5h\x1b[?2004h\x1b(0\x1b[8mhidden";
    shell_poll(&console);
    termsim_t sim = {0}, then;
    termsim_feed(&sim, a.out, a.out_len);
    CHECK(sim.alt && sim.margins && sim.reverse && sim.paste && sim.pen.colour && sim.pen.g0);
    then = sim;
    clear(&a);
    CHECK(console_hold(&console) != NULL);
    termsim_feed(&sim, a.out, a.out_len);
    CHECK(termsim_clean(&sim));                         // before the password's question
    clear(&a);
    conn.output = "\x1b[31mdrawn while locked";
    for (int i = 0; i < 5; i++) {
        shell_poll(&console);
        now_us += 100000;
    }
    CHECK_EQ(a.out_len, 0);
    CHECK(open_now);
    console_resume(&console);
    shell_poll(&console);
    termsim_feed(&sim, a.out, a.out_len);
    CHECK(termsim_same_modes(&sim, &then));
    CHECK(conn.cols == 132 && conn.rows == 50 && conn.redraws == 1);    // it draws again
    CHECK(strstr(a.out, "drawn while locked") != NULL);
    console_hold_poll();

    // It ends behind the lock.
    CHECK(console_hold(&console) != NULL);
    clear(&a);
    conn.gone = true;
    conn.output = "last words";
    for (int i = 0; i < 5; i++) {
        shell_poll(&console);
        now_us += 100000;
    }
    CHECK(!open_now);
    CHECK_EQ(a.out_len, 0);
    console_resume(&console);
    CHECK(strstr(a.out, "ssh: the connection was lost") != NULL);
    CHECK(!strstr(a.out, "\x1b[?1049l"));               // put back already
    console_hold_poll();
    shell_end(&console);
    shell_forget(&console);
}

TEST(a_locked_consoles_session_isnt_idle) {
    at_console();
    CHECK(console_hold(&console) != NULL);
    for (unsigned i = 0; i < 3 * SSHC_IDLE_MIN; i++) {
        now_us += MINUTE;
        shell_poll(&console);
    }
    CHECK(open_now && !idle_ends);
    console_resume(&console);
    console_hold_poll();
    shell_end(&console);
    shell_forget(&console);
}

TEST(locked_before_it_has_begun) {
    setup();
    memset(&console, 0, sizeof(console));
    shell_init(&console, &console_io, &a);
    console_hold_init(&console, &console_io, &a);
    sshc_shell(&console, &(sshc_target_t){.host = "nas", .port = 22});
    clear(&a);
    CHECK(console_hold(&console) != NULL);
    shell_poll(&console);
    now_us += 5000000;
    shell_poll(&console);
    CHECK_EQ(a.out_len, 0);
    console_resume(&console);
    shell_poll(&console);
    type(&a, "\x1b[40;90R");                            // the question for the size comes now
    shell_poll(&console);
    CHECK(conn.cols == 90 && conn.rows == 40 && !conn.sent_len);
    console_hold_poll();
    shell_end(&console);
    CHECK(!open_now);
    shell_forget(&console);
}

// Steps it, the clock going on by `ms` before each.
static void steps(shell_t *sh, int n, unsigned ms) {
    while (n--) {
        now_us += ms * 1000u;
        shell_poll(sh);
    }
}

static const char rm_line[] = "rm -rf /srv/data/tmp/builds/2026-12-24/some-old-directory-nobody-needs\r";

// What the server got is the beginning of `paste`, whole up to somewhere, and nothing after that.
static size_t cut_at(const char *paste) {
    size_t n = conn.sent_len;
    CHECK(n > 0 && n < strlen(paste) && !memcmp(conn.sent, paste, n));
    return n;
}

TEST(a_paste_that_was_cut_is_never_joined) {
    // Wherever in the line the cut comes, with the server going on in the middle of the paste.
    for (unsigned shift = 0; shift < sizeof(rm_line); shift++) {
        static char paste[4000];
        size_t n = 0;
        memset(paste, '#', shift);
        paste[n = shift] = '\r';
        n += shift ? 1 : 0;
        while (n + sizeof(rm_line) + 40 < sizeof(paste))
            n += (size_t)snprintf(paste + n, sizeof(paste) - n, "%secho the next line\r", rm_line);
        ssh_shell_t *s = over_ssh();
        conn.deaf = true;
        char part[1001];
        memcpy(part, paste, 1000);
        part[1000] = '\0';
        type(&a, part);
        steps(&s->sh, 25, 100);
        CHECK_EQ(a.at, a.in_len);                       // all read, so "~." would be seen
        CHECK(strstr(a.out, "from here on it is dropped") != NULL);
        conn.deaf = false;
        steps(&s->sh, 1, 100);
        for (size_t at = 1000; at < n; at += 300) {     // the rest of it still comes
            size_t some = strnlen(paste + at, 300);
            memcpy(part, paste + at, some);
            part[some] = '\0';
            type(&a, part);
            steps(&s->sh, 1, 100);
        }
        size_t sent = cut_at(paste);
        type(&a, "\r");                                 // too early: still part of it
        steps(&s->sh, 1, 100);
        steps(&s->sh, 12, 100);
        CHECK_EQ(conn.sent_len, sent);
        clear(&a);
        type(&a, "ls\r");                               // what is typed next goes there, but not Enter
        steps(&s->sh, 1, 10);
        CHECK(conn.sent_len == sent + 2 && !strcmp(conn.sent + sent, "ls"));
        CHECK(strstr(a.out, "Enter not sent") != NULL);
        type(&a, "and more\r\r");                      // at once, as from a second paste
        steps(&s->sh, 1, 10);
        CHECK(!strcmp(conn.sent + sent, "ls"));
        steps(&s->sh, 12, 100);
        if (shift % 2) {
            type(&a, "\r");
            steps(&s->sh, 1, 10);
            CHECK(!strcmp(conn.sent + sent, "ls\r"));   // the second is meant
        } else {
            type(&a, "\x15ls\r\r");
            steps(&s->sh, 1, 10);
            CHECK(!strcmp(conn.sent + sent, "ls\x15ls\r\r"));
        }
        type(&a, "~.");
        steps(&s->sh, 1, 10);
        CHECK(!open_now);
        free_shell(s, "");
    }
}

TEST(enter_after_the_line_was_cleared_goes) {
    ssh_shell_t *s = over_ssh();
    conn.deaf = true;
    for (int i = 0; i < 10; i++)
        type(&a, rm_line);
    steps(&s->sh, 25, 100);
    conn.deaf = false;
    steps(&s->sh, 12, 100);
    size_t sent = conn.sent_len;
    type(&a, "\x03ls\r");
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent + sent, "\x03ls\r"));
    CHECK(!strstr(a.out, "Enter not sent"));
    shell_end(&s->sh);
    free_shell(s, "");
}

TEST(the_end_of_a_cut_paste_is_sent_after_all) {
    ssh_shell_t *s = over_ssh();
    conn.deaf = true;
    type(&a, "\x1b[200~");
    for (int i = 0; i < 10; i++)
        type(&a, rm_line);
    type(&a, "\x1b[201~");
    steps(&s->sh, 25, 100);
    conn.deaf = false;
    steps(&s->sh, 14, 100);
    CHECK(conn.sent_len > 12 && !memcmp(conn.sent, "\x1b[200~", 6));
    CHECK(!strcmp(conn.sent + conn.sent_len - 6, "\x1b[201~"));
    CHECK(strstr(conn.sent, "\x1b[201~") == conn.sent + conn.sent_len - 6);
    // Pasted again while the first is still stuck: the first one's end is still owed, once.
    size_t sent = conn.sent_len;
    conn.deaf = true;
    for (int k = 0; k < 2; k++) {
        type(&a, "\x1b[200~");
        for (int i = 0; i < 10; i++)
            type(&a, rm_line);
        type(&a, "\x1b[201~");
        steps(&s->sh, 25, 100);
    }
    conn.deaf = false;
    steps(&s->sh, 14, 100);
    CHECK(!memcmp(conn.sent + sent, "\x1b[200~", 6) && !strstr(conn.sent + sent + 6, "\x1b[200~"));
    CHECK(strstr(conn.sent + sent, "\x1b[201~") == conn.sent + conn.sent_len - 6);
    // One that is dropped whole leaves nothing behind.
    sent = conn.sent_len;
    conn.deaf = true;
    for (int i = 0; i < 10; i++)
        type(&a, rm_line);
    type(&a, "\x1b[200~more\x1b[201~");
    steps(&s->sh, 25, 100);
    conn.deaf = false;
    steps(&s->sh, 14, 100);
    CHECK(!strchr(conn.sent + sent, '\x1b'));
    shell_end(&s->sh);
    free_shell(s, "");
}

TEST(a_size_that_comes_late_is_never_typed) {
    // Locked before the job has the terminal: it is asked on resume, not before.
    setup();
    memset(&console, 0, sizeof(console));
    shell_init(&console, &console_io, &a);
    console_hold_init(&console, &console_io, &a);
    CHECK(console_hold(&console) != NULL);              // as while it logs in
    sshc_shell(&console, &(sshc_target_t){.host = "nas", .port = 22});
    steps(&console, 60, 100);
    CHECK(!strstr(a.out, "\x1b[6n"));
    console_resume(&console);
    CHECK(!strstr(a.out, "\x1b[6n"));
    steps(&console, 1, 10);
    CHECK(strstr(a.out, "\x1b[6n") != NULL);
    // Locked again before the answer: asked again.
    CHECK(console_hold(&console) == NULL);              // the password's shell isn't freed yet
    console_hold_poll();
    CHECK(console_hold(&console) != NULL);
    clear(&a);
    steps(&console, 3, 100);
    console_resume(&console);
    steps(&console, 1, 10);
    CHECK(strstr(a.out, "\x1b[6n") != NULL);
    steps(&console, 100, 100);                          // and the answer comes ten seconds later
    type(&a, "a\x1b[40;90Rb");
    steps(&console, 1, 10);
    CHECK(conn.cols == 90 && conn.rows == 40);
    CHECK(!strcmp(conn.sent, "ab"));
    type(&a, "\x1b[41;91R");                            // it was asked twice
    steps(&console, 1, 10);
    CHECK(!strcmp(conn.sent, "ab") && conn.cols == 91);
    console_hold_poll();
    shell_end(&console);
    shell_forget(&console);
}

TEST(keys_that_look_like_an_answer) {
    setup();
    memset(&console, 0, sizeof(console));
    shell_init(&console, &console_io, &a);
    console_hold_init(&console, &console_io, &a);
    type(&a, "ssh nas\r");
    steps(&console, 2, 10);
    type(&a, "\x1b");                                   // Escape alone goes after a moment
    steps(&console, 1, 10);
    CHECK_EQ(conn.sent_len, 0);
    steps(&console, 3, 100);
    CHECK(!strcmp(conn.sent, "\x1b"));
    type(&a, "\x1b[1;2R");                              // Shift-F3
    steps(&console, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b\x1b[1;2R") && !conn.cols);
    type(&a, "\x1b[24;80R");
    steps(&console, 1, 10);
    CHECK(conn.cols == 80 && conn.sent_len == 7);
    shell_end(&console);
    shell_forget(&console);
}

#define ASK "\x1b[999;999H\x1b[6n"             // as fsterm.c asks

// A full-screen program there asks the terminal for its size: the client answers, with the size it
// told the server, and the terminal never sees the question.
TEST(a_program_there_is_told_the_size) {
    ssh_shell_t *s = over_ssh();
    conn.output = ASK;
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b[30;100R"));
    CHECK(!strstr(a.out, "6n"));
    a.cols = 120;                                       // the window changes: it is asked again
    a.rows = 45;
    shell_raw_key(&s->sh, KEY_RESIZED);
    steps(&s->sh, 1, 10);
    CHECK(conn.cols == 120 && conn.rows == 45);
    conn.sent_len = 0;
    conn.output = ASK;
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b[45;120R"));
    conn.sent_len = 0;                                  // where the cursor is, isn't known here
    conn.sent[0] = '\0';
    conn.output = "\x1b[5;5H\x1b[6n";
    steps(&s->sh, 3, 100);
    CHECK_EQ(conn.sent_len, 0);
    a.cols = a.rows = 0;                                // nor the size, if this client didn't say it
    conn.output = ASK;
    steps(&s->sh, 3, 100);
    CHECK_EQ(conn.sent_len, 0);
    a.cols = 80;                                        // one row would read as a key
    a.rows = 1;
    conn.output = ASK;
    steps(&s->sh, 3, 100);
    CHECK_EQ(conn.sent_len, 0);
    shell_end(&s->sh);
    free_shell(s, "");
}

// Attached from another terminal, the program there is told that one's size.
TEST(after_attach_the_new_terminals_size_is_told) {
    ssh_shell_t *s = over_ssh();
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    detach_poll(now_us, any, NULL);
    CHECK(!conn.sent_len);
    detach_attach(s, &ssh_io, &b, 0, now_us);
    conn.output = ASK;
    steps(&s->sh, 1, 10);
    CHECK(conn.cols == 70 && conn.rows == 20);
    CHECK(!strcmp(conn.sent, "\x1b[20;70R"));
    shell_end(&s->sh);
    free_shell(s, "");
}

// The answer isn't typed into a paste, nor behind keys that wait, nor long after the question.
TEST(the_size_is_told_between_keys_or_not_at_all) {
    ssh_shell_t *s = over_ssh();
    type(&a, "\x1b[200~some");
    steps(&s->sh, 1, 10);
    conn.output = ASK;
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b[200~some"));
    type(&a, "thing\x1b[201~");
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b[200~something\x1b[201~\x1b[30;100R"));
    conn.sent_len = 0;
    conn.deaf = true;
    type(&a, "ab");
    conn.output = ASK;
    steps(&s->sh, 10, 100);
    conn.deaf = false;
    steps(&s->sh, 1, 10);
    CHECK(!strcmp(conn.sent, "ab\x1b[30;100R"));
    conn.sent_len = 0;
    conn.deaf = true;
    type(&a, "cd");
    conn.output = ASK;
    steps(&s->sh, 25, 100);
    conn.deaf = false;
    steps(&s->sh, 3, 100);
    CHECK(!strcmp(conn.sent, "cd"));
    shell_end(&s->sh);
    free_shell(s, "");
}

// On the console the size is what the terminal said, when it has.
TEST(at_the_console_the_terminals_answer_is_told) {
    at_console();
    conn.output = ASK;
    steps(&console, 1, 10);
    CHECK(!strcmp(conn.sent, "\x1b[50;132R"));
    shell_end(&console);
    shell_forget(&console);
}

// With someone there: what was typed for the other machine is dropped. Detached: the note waits.
TEST(ended_by_root_the_terminal_is_given_back) {
    ssh_shell_t *s = over_ssh();
    type(&a, "rm -r x\r");
    ended_by_root = true;
    shell_poll(&s->sh);
    CHECK(!open_now && !shell_job_running(&s->sh));
    CHECK(!strstr(a.out, "rm -r"));
    CHECK(strstr(a.out, "\x1b[?25h") != NULL);
    CHECK(strstr(a.out, "\r\nssh: closed: root ended this connection") != NULL);
    ended_by_root = false;
    shell_poll(&s->sh);
    CHECK(!strstr(a.out, "rm"));                    // nor is it run here
    free_shell(s, "");

    s = over_ssh();
    const char *why;
    CHECK(detach_shell(s, now_us, &why));
    detached_for(1 * MINUTE);
    CHECK(open_now);
    ended_by_root = true;
    detached_for(1 * MINUTE);
    CHECK(!open_now);
    CHECK(!strstr(a.out, "root ended"));
    ended_by_root = false;
    detached_for(5 * MINUTE);
    detach_attach(s, &ssh_io, &b, 0, now_us);
    CHECK(strstr(b.out, "ssh: closed: root ended this connection") != NULL);
    free_shell(s, "");
}

TEST_MAIN(
    RUN(a_detached_session_whose_server_is_gone_ends);
    RUN(a_detached_session_ends_once_it_is_idle);
    RUN(a_detached_session_that_has_more_to_say_goes_on);
    RUN(a_terminal_that_stands_still_holds_it_for_a_minute);
    RUN(another_terminal_is_made_as_the_first_was);
    RUN(a_server_that_takes_nothing_can_be_left);
    RUN(what_was_typed_there_isnt_run_here);
    RUN(the_consoles_lock_puts_the_terminal_back_and_the_session_goes_on);
    RUN(a_locked_consoles_session_isnt_idle);
    RUN(locked_before_it_has_begun);
    RUN(a_paste_that_was_cut_is_never_joined);
    RUN(enter_after_the_line_was_cleared_goes);
    RUN(the_end_of_a_cut_paste_is_sent_after_all);
    RUN(a_size_that_comes_late_is_never_typed);
    RUN(keys_that_look_like_an_answer);
    RUN(a_program_there_is_told_the_size);
    RUN(after_attach_the_new_terminals_size_is_told);
    RUN(the_size_is_told_between_keys_or_not_at_all);
    RUN(at_the_console_the_terminals_answer_is_told);
    RUN(ended_by_root_the_terminal_is_given_back);
    CHECK_EQ(heap_tag_used(HEAP_NET), 0);
)
