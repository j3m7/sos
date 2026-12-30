// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// irc [setup | show | forget]
// irc [-p] [-u <account> [-s <secret>]] -n <nickname> <server>[:<port>]
//
// IRC as a program: its session and conversations (irc_session.c, irc_client.c), over the calls on connections and the
// screen's. It was the first client of those calls (docs/design/program-net.md §10, step 4), and is small: no colours,
// no list of conversations, and nothing said is kept. Alone it connects with the saved settings (setup.h). The password is the user's secret of that name (`secret add`), which core 0
// sends: the program never has it.

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/utf8cut.h"
#include "irc_client.h"
#include "net/progconn_abi.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#include "screen.h"
#include "setup.h"
#include "shell/charwidth.h"

#define CTRL(c) ((c) & 0x1f)
#define ROWS    200                     // of the terminal, at most
#define TICK_MS 1000                    // the session's own times are looked at this often

static irc_client_t client;
static char lines[32 * 1024];
static int conn = -1;
static char typed[IRC_LINE_MAX + 1];    // UTF-8
static size_t typed_len, cursor;
static size_t up;                       // rows scrolled back
static size_t drawn;                    // the log's end then
static const char *state = "connecting";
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

// --- the screen --------------------------------------------------------------------------------------

static size_t seq(const char *s) { return utf8_seq_len(*s); }

static int width(const char *s) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x80)
        return 1;
    uint32_t cp = c & (0xffu >> (seq(s) + 1));
    for (size_t i = 1; i < seq(s); i++)
        cp = cp << 6 | ((unsigned char)s[i] & 0x3f);
    return charwidth(cp);
}

// Where the row starting at `at` ends: behind the last space that fits, or where the columns do.
static size_t row_end(const char *s, size_t at, int cols) {
    int col = 0;
    size_t space = 0, p = at;
    while (s[p]) {
        int w = width(s + p);
        if (col + w > cols)
            return space ? space : p > at ? p : p + seq(s + p);
        col += w;
        p += seq(s + p);
        if (s[p - 1] == ' ')
            space = p;
    }
    return p;
}

typedef struct { const char *at; size_t n; } row_t;

static size_t rows_of(const char *s, int cols) {
    size_t n = 1;
    for (size_t p = row_end(s, 0, cols); s[p]; n++)
        p = row_end(s, p, cols);
    return n;
}

// The rows above the status row, from the newest line back.
static void draw_log(int rows, int cols) {
    static row_t shown[ROWS];
    size_t want = (size_t)rows, n = 0, end = irc_log_end(&client.log), at;
    if (up) {                           // scrolled back: what is shown stays, and no further than the oldest row
        size_t total = 0;
        for (at = client.log.first; at < end; at += strlen(irc_log_line(&client.log, at)) + 1) {
            size_t k = rows_of(irc_log_line(&client.log, at), cols);
            total += k;
            if (at >= drawn)
                up += k;
        }
        size_t most = total > want ? total - want : 0;
        if (up > most)
            up = most;
    }
    drawn = end;
    size_t skip = up;
    at = end;
    while (n < want) {
        size_t before = irc_log_before(&client.log, at);
        if (before == at)
            break;
        at = before;
        const char *s = irc_log_line(&client.log, at);
        size_t start[IRC_LOG_LINE / 8 + 2], k = 0, p = 0;
        do {
            start[k++] = p;
            p = row_end(s, p, cols);
        } while (s[p] && k < sizeof start / sizeof *start - 1);
        start[k] = p;
        while (k-- && n < want) {
            if (skip)
                skip--;
            else
                shown[n++] = (row_t){ s + start[k], start[k + 1] - start[k] };
        }
    }
    static char text[1024];
    for (size_t r = 0; r < want; r++) {
        screen_row((int)r);
        if (r + n < want)
            continue;
        row_t w = shown[want - 1 - r];
        size_t len = w.n < sizeof text - 1 ? w.n : sizeof text - 1;
        memcpy(text, w.at, len);
        text[len] = '\0';
        screen_text(0, text);
    }
}

static void draw(void) {
    int rows, cols;
    screen_size(&rows, &cols);
    if (rows > ROWS)
        rows = ROWS;
    if (rows < 3 || cols < 10)
        return;
    draw_log(rows - 2, cols);
    char name[IRC_NAME_MAX] = "(no channel)", nick[IRC_NAME_MAX], status[3 * IRC_NAME_MAX + 100];
    int unread = 0;
    if (client.current >= 0)
        irc_plain_name(name, sizeof name, client.target[client.current].name);
    irc_plain_name(nick, sizeof nick, client.s.nick);
    for (unsigned i = 0; i < client.targets; i++)
        unread += client.target[i].unread != 0;
    int n = snprintf(status, sizeof status, " %s | %s on %s%s%s", name, nick, conf.host, *state ? " | " : "", state);
    if (unread)
        n += snprintf(status + n, sizeof status - (size_t)n, " | %d with news: Ctrl-N", unread);
    if (up)
        snprintf(status + n, sizeof status - (size_t)n, " | PgDn: newer");
    screen_row(rows - 2);
    screen_text(SCREEN_REVERSE, status);
    // The typed line, from where the cursor's column is on the screen.
    size_t from = 0;
    int col = 0;
    for (size_t p = 0; p < cursor; p += seq(typed + p))
        col += width(typed + p);
    while (col > cols - 4) {
        col -= width(typed + from);
        from += seq(typed + from);
    }
    screen_row(rows - 1);
    screen_text(0, "> ");
    screen_text(0, typed + from);
    screen_cursor(rows - 1, 2 + col);
}

// --- keys --------------------------------------------------------------------------------------------

static size_t back(size_t p) {
    while (p && ((unsigned char)typed[--p] & 0xc0) == 0x80) {}
    return p;
}

static void cut(size_t from, size_t to) {
    memmove(typed + from, typed + to, typed_len - to + 1);
    typed_len -= to - from;
    cursor = from;
}

static void insert(uint32_t cp) {
    char c[4];
    size_t n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    if (typed_len + n >= sizeof typed)
        return;
    for (size_t i = n; i-- > 1; cp >>= 6)
        c[i] = (char)(0x80 | (cp & 0x3f));
    c[0] = (char)(n == 1 ? cp : (0xf00u >> n & 0xff) | cp);
    memmove(typed + cursor + n, typed + cursor, typed_len - cursor + 1);
    memcpy(typed + cursor, c, n);
    typed_len += n;
    cursor += n;
}

// False: done with.
static bool leave(void) {
    if (client.s.st != IRC_S_READY || conn < 0)
        return false;
    irc_session_quit(&client.s, NULL, now_ms());
    state = "leaving";
    return true;
}

static void channels(void) {
    if (!client.targets)
        irc_client_say(&client, "no conversations yet: /join #channel");
    for (unsigned i = 0; i < client.targets; i++) {
        char name[IRC_NAME_MAX], text[IRC_NAME_MAX + 40];
        irc_plain_name(name, sizeof name, client.target[i].name);
        snprintf(text, sizeof text, "%s%s", name, client.target[i].unread ? ", with news" : "");
        irc_client_say(&client, text);
    }
}

static bool enter(void) {
    static char line[sizeof typed];
    if (!typed_len)
        return true;
    memcpy(line, typed, typed_len + 1);
    irc_did_t did = irc_client_input(&client, line, now_ms());
    if (did == IRC_SHOW_CHANNELS)
        channels();
    if (did != IRC_KEEP)
        cut(0, typed_len);
    up = 0;
    if (did == IRC_LEAVE && client.s.st == IRC_S_QUIT)
        state = "leaving";
    return did != IRC_LEAVE || client.s.st == IRC_S_QUIT;
}

static bool key(int k) {
    int rows;
    screen_size(&rows, NULL);
    size_t page = rows > 4 ? (size_t)rows - 3 : 1;
    switch (k) {
    case '\r': case '\n':     return enter();
    case CTRL('Q'):           return leave();
    case CTRL('O'):           channels(); up = 0; break;
    case CTRL('N'):           irc_client_turn(&client, 1); break;
    case CTRL('P'):           irc_client_turn(&client, -1); break;
    case CTRL('U'):           cut(0, cursor); break;
    case 0x7f: case '\b':     if (cursor) cut(back(cursor), cursor); break;
    case SCREEN_DELETE:       if (cursor < typed_len) cut(cursor, cursor + seq(typed + cursor)); break;
    case SCREEN_LEFT:         cursor = back(cursor); break;
    case SCREEN_RIGHT:        if (cursor < typed_len) cursor += seq(typed + cursor); break;
    case SCREEN_HOME: case CTRL('A'): cursor = 0; break;
    case SCREEN_END: case CTRL('E'):  cursor = typed_len; break;
    case SCREEN_PGUP:         up += page; break;
    case SCREEN_PGDN:         up = up > page ? up - page : 0; break;
    default:
        if (k >= SCREEN_CHAR && k < SCREEN_RESIZED)
            insert((uint32_t)(k - SCREEN_CHAR));
        else if (k >= ' ' && k < 0x7f)
            insert((uint32_t)k);
    }
    return true;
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
        state = "logging in";
        irc_client_start(&client, &io, conf.nick, conf.user[0] ? conf.user : NULL, NULL, 0, now_ms());
    }
    irc_state_t s = irc_session_step(&client.s, now_ms());
    if (s == IRC_S_READY && !*ready) {
        *ready = true;
        state = "";
        irc_client_say(&client, "logged in: /join #channel, /help");
    } else if (s == IRC_S_FAILED && *ready) {
        irc_client_say(&client, irc_session_error(&client.s));
        irc_client_say(&client, "disconnected: Ctrl-Q leaves");
        state = "disconnected";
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
    if (screen_open(NULL, NULL) < 0) {
        perror("irc: screen");
        return 1;
    }
    irc_client_init(&client, lines, sizeof lines);
    strcpy(client.s.nick, conf.nick);
    conn = call(SOS_CALL_CONNECT, ptr(&to), sizeof to, 0);
    bool started = false, ready = false, go = conn >= 0;
    if (!go)
        snprintf(why, sizeof why, conn == -SOS_ENOSYS ? "this firmware has no calls for connections" : "no connection (%d)", conn);
    login.handle = conn;
    while (go) {
        stamp();
        client.typing = typed_len != 0;
        if (!step(&started, &ready))
            break;
        draw();
        if (screen_show() < 0) {
            snprintf(why, sizeof why, "the screen: %s", strerror(errno));
            break;
        }
        sos_poll_t on[2] = { { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ }, { .handle = conn, .want = SOS_POLL_READ } };
        // Until it is open every state is news: a look now and then. A line that didn't fit waits for room.
        if (!started)
            on[1].want = SOS_POLL_WRITE;
        else if (client.s.wire_len || client.s.login_due)
            on[1].want |= SOS_POLL_WRITE;
        uint32_t ms = now_ms();
        int wait = started && irc_session_busy(&client.s, ms) && conn >= 0 ? 0 : TICK_MS;
        int n = call(SOS_CALL_POLL, ptr(on), conn >= 0 ? 2 : 1, wait);
        if (n < 0) {
            snprintf(why, sizeof why, "waiting for the server: %s", strerror(-n));
            break;
        }
        if (on[0].got)
            for (int k; go && (k = screen_key(0)) != SCREEN_NO_KEY;) {
                go = k >= 0 && key(k);
                if (k < 0)
                    snprintf(why, sizeof why, "the keys: %s", strerror(errno));
            }
    }
    screen_close();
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
