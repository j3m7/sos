// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// irc [setup | show | forget]
// irc [-p] [-u <account> [-s <secret>]] -n <nickname> <server>[:<port>]
//
// IRC as a program: its session and conversations (irc_session.c, irc_client.c), over the calls on connections, and its
// screen (irc_view.c) over sdk/view. It was the first client of those calls (docs/design/program-net.md §10, step 4), and is small: no colours,
// and nothing said is kept. Alone it connects with the saved settings (setup.h). The password is the user's secret of that name (`secret add`), which core 0
// sends: the program never has it.

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "edit/list.h"
#include "irc_client.h"
#include "irc_view.h"
#include "net/progconn_abi.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#include "setup.h"
#include "view.h"

#define TICK_MS 1000                    // the session's own times are looked at this often

static irc_client_t client;
static char lines[32 * 1024];
static int conn = -1;
static irc_view_t view;
static list_t list;                     // the conversations, over it
static bool picking;                    // ... which is shown
static irc_conf_t conf;
static sos_secret_send_t login;
static int login_at;
static char why[200];                   // it failed for this
static bool no_secret, other_secret;    // ... which was the stored secret: there is none, or it is another server's
static bool untrusted;                  // ... which was the server's certificate: no root for it here

static int call(int number, int a, int b, int c) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}
static int ptr(const void *p) { return (int)(uintptr_t)p; }

static uint32_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

// --- the connection ----------------------------------------------------------------------------------

static int io_read(void *ctx, uint8_t *to, size_t cap) {
    (void)ctx;
    int n = call(SOS_CALL_READ, conn, ptr(to), (int)cap);
    return n > 0 ? n : n == -SOS_EAGAIN ? 0 : -1;
}

static int io_write(void *ctx, const uint8_t *from, size_t n) {
    (void)ctx;
    int r = call(SOS_CALL_WRITE, conn, ptr(from), (int)n);
    return r == -SOS_EAGAIN ? 0 : r;
}

static const char *secret_error(int e) {
    switch (e) {
    case -SOS_ENOENT: return "there is none of that name";
    case -SOS_EACCES: return "it isn't for this server";
    case -SOS_EIO:    return "it doesn't open any more, or the connection was lost";
    default:          return "it can't be sent";
    }
}

static int io_login(void *ctx) {
    (void)ctx;
    while (login_at < 3) {
        int r = login_at == 1 ? call(SOS_CALL_SECRET_SEND, ptr(&login), sizeof login, 0)
                              : io_write(NULL, (const uint8_t *)(login_at ? "\r\n" : "AUTHENTICATE "), login_at ? 2 : 13);
        if (r == -SOS_EAGAIN || (login_at != 1 && !r))
            return 0;
        if (r < 0) {
            if (login_at == 1)
                {
                snprintf(why, sizeof why, "the secret \"%s\": %s", login.name, secret_error(r));
                no_secret = r == -SOS_ENOENT || r == -SOS_EACCES;
                other_secret = r == -SOS_EACCES;
            }
            return -1;
        }
        login_at++;
    }
    return 1;
}

// A program is told of this in words only (src/tls/tls_errtext.c; tests/test.sh compares them).
#define UNTRUSTED "isn't signed by a root this firmware trusts"

static void conn_error(void) {
    static sos_conn_info_t i;
    char text[sizeof i.error];
    if (call(SOS_CALL_CONN_INFO, conn, ptr(&i), sizeof i) > 0 && i.error[0]) {
        untrusted = strstr(i.error, UNTRUSTED) != NULL;
        irc_plain(text, sizeof text, i.error);
        snprintf(why, sizeof why, "%s", text);
    } else {
        snprintf(why, sizeof why, "the connection was closed");
    }
}

// --- the conversations: a list over the screen ---------------------------------------------------------

static size_t row_count(void *ctx) { return ((irc_client_t *)ctx)->targets; }

static void row_text(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    const irc_target_t *t = &((irc_client_t *)ctx)->target[i];
    char name[IRC_NAME_MAX], news[24] = "";
    irc_plain_name(name, sizeof name, t->name);
    if (t->unread)
        snprintf(news, sizeof news, "%u new", t->unread);
    size_t n = list_cell(out, cap, 0, name, cols > 60 ? 32 : cols / 2);
    snprintf(out + n, cap - n, " %s%s", news, t->in ? "" : "(not in it)");
}

static unsigned row_attr(void *ctx, size_t i) { return ((irc_client_t *)ctx)->target[i].unread ? LIST_BOLD : 0; }

static void pick(void) {
    list_source_t src = { .count = row_count, .row = row_text, .attr = row_attr, .ctx = &client };
    list_init(&list, "conversations", src, "");
    list_set_empty(&list, "none yet: /join #channel");
    list_set_status(&list, "Enter: go there, q: back");
    if (client.current > 0)
        list_goto(&list, (size_t)client.current);
    picking = true;
}

// A step of the connection, with the list's cursor kept on its conversation: others may go.
static irc_state_t session_step(void) {
    size_t at = picking ? list_cursor(&list) : LIST_NO_ROW, end = irc_log_end(&client.log);
    char name[IRC_NAME_MAX] = "";
    if (at < client.targets)
        strcpy(name, client.target[at].name);
    irc_state_t s = irc_session_step(&client.s, now_ms());
    if (irc_log_end(&client.log) == end)
        return s;
    irc_view_log_changed(&view);
    if (picking) {
        size_t i = 0;
        while (i < client.targets && strcmp(client.target[i].name, name))
            i++;
        list_changed(&list, i < client.targets ? i : LIST_KEEP);
    }
    return s;
}

// --- keys --------------------------------------------------------------------------------------------

// False: done with.
static bool leave(void) {
    if (client.s.st != IRC_S_READY || conn < 0)
        return false;
    irc_session_quit(&client.s, NULL, now_ms());
    irc_view_state(&view, "leaving");
    return true;
}

static bool enter(void) {
    static char line[IRC_VIEW_LINE + 1];
    if (!irc_view_line(&view, line)) {
        prompt_message(&view.prompt, "the line is too long: not sent (Ctrl-E, then Ctrl-U clears it)");
        return true;
    }
    if (!line[0])
        return true;
    irc_did_t did = irc_client_input(&client, line, now_ms());
    irc_view_log_changed(&view);
    if (did != IRC_KEEP) {
        irc_view_clear_line(&view);
        view.follow = true;
    }
    if (did == IRC_SHOW_CHANNELS)
        pick();
    if (did == IRC_LEAVE && client.s.st == IRC_S_QUIT)
        irc_view_state(&view, "leaving");
    return did != IRC_LEAVE || client.s.st == IRC_S_QUIT;
}

static void list_took(int k) {
    list_action_t did = list_key(&list, k);
    if (did == LIST_OPEN)
        irc_client_go(&client, (int)list_cursor(&list));
    if (did == LIST_OPEN || did == LIST_QUIT) {
        picking = false;
        irc_view_log_changed(&view);
    }
}

static bool key(int k) {
    if (picking)
        return list_took(k), true;
    switch (irc_view_key(&view, k)) {
    case IRC_VIEW_ENTER:    return enter();
    case IRC_VIEW_LEAVE:    return leave();
    case IRC_VIEW_NEXT:     irc_client_turn(&client, 1); break;
    case IRC_VIEW_PREV:     irc_client_turn(&client, -1); break;
    case IRC_VIEW_CHANNELS: pick(); break;
    case IRC_VIEW_NONE:     break;
    }
    return true;
}

// The screen as it is now, and all the keys there are. False: done with, or `why`.
static bool show_and_keys(void) {
    for (;;) {
        if (view.behind) {
            view.behind = false;
            screen_changed(&view.scr);
        }
        int k = view_key(picking ? list_screen(&list) : &view.scr, 0);
        if (k == VIEW_FAILED) {
            if (!view_interrupted())
                snprintf(why, sizeof why, "the screen: %s", strerror(errno));
            return false;
        }
        if (k == KEYS_NONE)
            return true;
        if (k != KEY_RESIZED) {
            if (!key(k))
                return false;
        } else if (picking) {
            list_resize(&list, view_rows(), view_cols());
        } else {
            irc_view_resize(&view, view_rows(), view_cols());
        }
    }
}

// --- the run -----------------------------------------------------------------------------------------

static void stamp(void) {
    time_t t = time(NULL);
    struct tm *l = t == (time_t)-1 ? NULL : localtime(&t);
    if (l)
        snprintf(client.stamp, sizeof client.stamp, "%02u:%02u", (unsigned)l->tm_hour % 24, (unsigned)l->tm_min % 60);
}

// One step of the connection. False: it is over, and `why` says it if it never got to a login.
static bool step(bool *started, bool *ready) {
    if (conn < 0)
        return true;
    if (!*started) {
        static sos_conn_info_t i;
        if (call(SOS_CALL_CONN_INFO, conn, ptr(&i), sizeof i) < 0 || i.state == SOS_CONN_FAILED || i.state == SOS_CONN_ENDED) {
            conn_error();
            return false;
        }
        if (i.state != SOS_CONN_READY && i.state != SOS_CONN_CLEAR)
            return true;
        irc_io_t io = { io_read, io_write, NULL, io_login };
        *started = true;
        irc_view_state(&view, "logging in");
        irc_client_start(&client, &io, conf.nick, conf.user[0] ? conf.user : NULL, NULL, 0, now_ms());
    }
    irc_state_t s = session_step();
    if (s == IRC_S_READY && !*ready) {
        *ready = true;
        irc_client_say(&client, "logged in: /join #channel, /help");
        irc_view_state(&view, "");
    } else if (s == IRC_S_FAILED && *ready) {
        irc_client_say(&client, irc_session_error(&client.s));
        irc_client_say(&client, "disconnected: Ctrl-Q leaves");
        irc_view_state(&view, "disconnected");
        call(SOS_CALL_CLOSE, conn, 0, 0);
        conn = -1;
    } else if (s == IRC_S_FAILED) {
        if (!why[0])
            snprintf(why, sizeof why, "%s", irc_session_error(&client.s));
        return false;
    }
    return s != IRC_S_DONE;
}

static int usage(void) {
    fprintf(stderr, "usage: irc [setup | show | forget]\n"
                    "       irc [-p] [-u <account> [-s <secret>]] -n <nickname> <server>[:<port>]\n");
    return 2;
}

// The typed line into conf. 0, or the exit status, with the reason said.
static int arguments(int argc, char **argv) {
    const char *err = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && !err; i++) {
        if (!strcmp(argv[i], "-p"))
            conf.plain = true;
        else if (i + 1 < argc && !strcmp(argv[i], "-n"))
            err = irc_conf_nick(&conf, argv[++i]);
        else if (i + 1 < argc && !strcmp(argv[i], "-u"))
            err = irc_conf_user(&conf, argv[++i]);
        else if (i + 1 < argc && !strcmp(argv[i], "-s"))
            err = irc_conf_secret(&conf, argv[++i]);
        else
            return usage();
    }
    if (!err && (i + 1 != argc || !conf.nick[0] || (conf.secret[0] && !conf.user[0])))
        return usage();
    if (!err)
        err = irc_conf_server(&conf, argv[i]);
    if (!err && conf.user[0] && conf.plain)
        err = "a password is sent over TLS only: leave out -p or -u";
    if (err)
        fprintf(stderr, "irc: %s\n", err);
    return err ? 2 : 0;
}

int main(int argc, char **argv) {
    static sos_connect_t to = { .bytes = sizeof to, .timeout_ms = 30000 };
    if (argc == 2 && !strcmp(argv[1], "setup"))
        return setup_ask();
    if (argc == 2 && !strcmp(argv[1], "show"))
        return setup_show();
    if (argc == 2 && !strcmp(argv[1], "forget"))
        return setup_forget();
    bool old = false;
    if (argc == 1 && !setup_load(&conf, &old))
        return 1;
    int bad = argc == 1 ? 0 : arguments(argc, argv);
    if (bad)
        return bad;
    if (!conf.secret[0])
        strcpy(conf.secret, IRC_SECRET);
    to.port = conf.port;
    to.flags = conf.plain ? SOS_CONN_PLAIN : SOS_CONN_TLS;
    strcpy(to.host, conf.host);
    if (conf.user[0]) {                 // NUL, the name, NUL, and core 0 puts the password behind it
        login = (sos_secret_send_t){ .bytes = sizeof login, .form = SOS_SECRET_BASE64 };
        strcpy(login.name, conf.secret);
        strcpy((char *)login.text + 1, conf.user);
        login.before = (uint16_t)(strlen(conf.user) + 2);
    }
    if (view_open() < 0) {
        perror("irc: screen");
        return 1;
    }
    view_ctrl_c_ends();
    irc_client_init(&client, lines, sizeof lines);
    strcpy(client.s.nick, conf.nick);
    irc_view_init(&view, &client, conf.host);
    irc_view_state(&view, "connecting");
    conn = call(SOS_CALL_CONNECT, ptr(&to), sizeof to, 0);
    bool started = false, ready = false, go = conn >= 0;
    if (!go)
        snprintf(why, sizeof why, conn == -SOS_ENOSYS ? "this firmware has no calls for connections" : "no connection (%d)", conn);
    login.handle = conn;
    while (go) {
        stamp();
        client.typing = !ui_line_empty(&view.typed);
        if (!step(&started, &ready))
            break;
        if (picking && list_busy(&list))
            list_step(&list, view_now_us());
        go = show_and_keys();
        if (!go)
            break;
        sos_poll_t on[2] = { { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ }, { .handle = conn, .want = SOS_POLL_READ } };
        // Until it is open every state is news: a look now and then. A line that didn't fit waits for room.
        if (!started)
            on[1].want = SOS_POLL_WRITE;
        else if (client.s.wire_len || client.s.login_due)
            on[1].want |= SOS_POLL_WRITE;
        uint32_t ms = now_ms();
        int wait = (started && irc_session_busy(&client.s, ms) && conn >= 0) || (picking && list_busy(&list)) ? 0 : TICK_MS;
        int n = call(SOS_CALL_POLL, ptr(on), conn >= 0 ? 2 : 1, wait);
        if (n < 0) {
            snprintf(why, sizeof why, "waiting for the server: %s", strerror(-n));
            break;
        }
    }
    view_close();
    if (view_interrupted())
        return 130;
    if (why[0]) {
        fprintf(stderr, "irc: %s:%u: %s\n", conf.host, (unsigned)conf.port, why);
        if (no_secret && old)
            fprintf(stderr, SETUP_OLD_PASSWORD);
        if (no_secret)
            setup_how_to_add(stderr, &conf, other_secret);
        if (untrusted)
            fprintf(stderr, "irc: to trust its root, run 'tls roots add %s:%u' as root (man tls)\n", conf.host, (unsigned)conf.port);
        return 1;
    }
    return 0;
}
