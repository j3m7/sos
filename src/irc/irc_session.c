// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An IRC session (see irc_session.h).

#include "irc/irc_session.h"

#include <stdio.h>
#include <string.h>

#include "core/utf8cut.h"

// How far SASL is (auth_at).
enum { AUTH_LS, AUTH_REQ, AUTH_PLAIN, AUTH_SENT, AUTH_DONE };

// Not optimized away.
static void wipe(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--)
        *b++ = 0;
}

void irc_session_wipe(irc_session_t *s) {
    wipe(s, sizeof(*s));
}

// The end: the password's copies go with it.
static void end(irc_session_t *s, irc_state_t st) {
    s->st = st;
    wipe(s->sasl, sizeof(s->sasl));
    wipe(s->wire, sizeof(s->wire));
    wipe(s->queue, sizeof(s->queue));
    s->wire_len = s->wire_at = s->queue_len = 0;
    s->pong_due = s->ping_due = s->login_due = false;
}

// "<what>" or "<what>: <the server's words>".
static void fail(irc_session_t *s, const char *what, const char *theirs) {
    if (s->st == IRC_S_FAILED || s->st == IRC_S_DONE)
        return;
    if (s->st == IRC_S_QUIT) {          // left already: how the connection ended is no news
        end(s, IRC_S_DONE);
        return;
    }
    if (theirs && *theirs) {
        char text[IRC_ERROR_MAX];
        irc_plain(text, sizeof(text), theirs);
        char whole[2 * IRC_ERROR_MAX];
        snprintf(whole, sizeof(whole), "%s: %s", what, text);
        utf8_copy(s->error, sizeof(s->error), whole);
    } else {
        utf8_copy(s->error, sizeof(s->error), what);
    }
    end(s, IRC_S_FAILED);
}

const char *irc_session_error(const irc_session_t *s) {
    return s->error;
}

bool irc_session_is_me(const irc_session_t *s, const char *name) {
    return irc_same(name, s->nick, !s->ascii);
}

// --- sending ---------------------------------------------------------------------------------------

static irc_sent_t queue(irc_session_t *s, const char *cmd, const char *const *args, unsigned n) {
    char line[IRC_LINE_MAX + 3];
    size_t len = irc_build(line, sizeof(line), cmd, args, n);
    irc_sent_t r = !len ? IRC_BAD : len > sizeof(s->queue) - s->queue_len ? IRC_FULL : IRC_SENT;
    if (r == IRC_SENT) {
        memcpy(s->queue + s->queue_len, line, len);
        s->queue_len += len;
    }
    wipe(line, sizeof(line));
    return r;
}

// The login's own lines: always short, and few.
static void say(irc_session_t *s, const char *cmd, const char *a, const char *b) {
    const char *args[] = {a, b};
    if (queue(s, cmd, args, b ? 2 : a ? 1 : 0) != IRC_SENT)
        fail(s, "the login's lines don't fit", NULL);
}

irc_sent_t irc_session_send(irc_session_t *s, const char *cmd, const char *const *args,
                            unsigned n) {
    return s->st == IRC_S_READY ? queue(s, cmd, args, n) : IRC_OFFLINE;
}

static void count_credit(irc_session_t *s, uint32_t now_ms) {
    uint32_t gained = now_ms - s->credit_at;
    s->credit_at = now_ms;
    uint32_t most = IRC_BURST * IRC_LINE_MS;
    s->credit_ms = gained > most - s->credit_ms ? most : s->credit_ms + gained;
}

// The next line onto the wire: a PING's answer first, then a PING of ours, which need no room in
// the queue; then the queue's oldest, if its turn has come (the login's lines don't wait).
static bool next_line(irc_session_t *s) {
    s->wire_at = s->wire_len = 0;
    if (s->pong_due) {
        const char *args[] = {s->pong};
        s->pong_due = false;
        s->wire_len = irc_build(s->wire, sizeof(s->wire), "PONG", args, 1);
        if (s->wire_len)
            return true;
    }
    if (s->ping_due) {
        const char *args[] = {"sos"};
        s->ping_due = false;
        s->wire_len = irc_build(s->wire, sizeof(s->wire), "PING", args, 1);
        return true;
    }
    if (!s->queue_len)
        return false;
    if (s->st == IRC_S_READY) {
        if (s->credit_ms < IRC_LINE_MS)
            return false;
        s->credit_ms -= IRC_LINE_MS;
    }
    size_t n = 0;
    while (s->queue[n] != '\n')                 // whole lines only are queued
        n++;
    n++;
    memcpy(s->wire, s->queue, n);
    s->wire_len = n;
    memmove(s->queue, s->queue + n, s->queue_len - n);
    s->queue_len -= n;
    wipe(s->queue + s->queue_len, n);
    return true;
}

static void send_some(irc_session_t *s, uint32_t now_ms) {
    count_credit(s, now_ms);
    // Its line stands between whole ones of ours.
    if (s->login_due && s->wire_at == s->wire_len && !s->queue_len) {
        int r = s->io.login(s->io.ctx);
        if (r < 0)
            fail(s, "the login couldn't be sent", NULL);
        if (r <= 0)
            return;
        s->login_due = false;
    }
    // Two lines a step at most: an answer and one of ours.
    for (int lines = 0; lines < 2; lines++) {
        if (s->wire_at == s->wire_len && !next_line(s))
            return;
        int n = s->io.write(s->io.ctx, (const uint8_t *)s->wire + s->wire_at,
                            s->wire_len - s->wire_at);
        if (n < 0) {
            fail(s, "the connection was lost", NULL);
            return;
        }
        s->wire_at += (size_t)n;
        if (s->wire_at < s->wire_len)
            return;
        wipe(s->wire, sizeof(s->wire));
        s->wire_at = s->wire_len = 0;
    }
}

bool irc_session_busy(const irc_session_t *s, uint32_t now_ms) {
    if (s->more || s->st == IRC_S_DONE || s->st == IRC_S_FAILED)
        return true;
    if (s->wire_len || (s->login_due && !s->queue_len))
        return false;                   // the connection takes no more now: look again later
    if (s->pong_due || s->ping_due)
        return true;
    return s->queue_len &&
           (s->st != IRC_S_READY || s->credit_ms + (now_ms - s->credit_at) >= IRC_LINE_MS);
}

// --- the login -------------------------------------------------------------------------------------

static void encode(char *out, const uint8_t *in, size_t n) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n)
            v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n)
            v |= in[i + 2];
        *out++ = set[v >> 18];
        *out++ = set[v >> 12 & 63];
        *out++ = i + 1 < n ? set[v >> 6 & 63] : '=';
        *out++ = i + 2 < n ? set[v & 63] : '=';
    }
    *out = '\0';
}

// The most SASL PLAIN encodes to is under 400 bytes: one AUTHENTICATE line, no empty one after it.
_Static_assert(sizeof(((irc_session_t *)0)->sasl) <= 400, "the login is one line");
_Static_assert(IRC_PASS_MAX + IRC_USER_MAX + 2 <=
                   3 * ((sizeof(((irc_session_t *)0)->sasl) - 1) / 4), "the encoded login fits");

bool irc_session_start(irc_session_t *s, const irc_io_t *io, irc_message_fn on_message, void *ctx,
                       const char *nick, const char *user, const char *pass, size_t n,
                       uint32_t now_ms) {
    memset(s, 0, sizeof(*s));
    s->io = *io;
    s->on_message = on_message;
    s->ctx = ctx;
    irc_reader_init(&s->in);
    s->started_ms = s->heard_ms = s->credit_at = now_ms;
    s->credit_ms = IRC_BURST * IRC_LINE_MS;
    if (!irc_nick_ok(nick)) {
        fail(s, "that nickname can't be used", NULL);
        return false;
    }
    strcpy(s->wanted, nick);
    strcpy(s->nick, nick);
    if (user) {
        size_t u = strlen(user);
        if (!u || u > IRC_USER_MAX || (pass ? !n || n > IRC_PASS_MAX || memchr(pass, '\0', n) : !io->login)) {
            fail(s, "that login name or password can't be sent", NULL);
            return false;
        }
        s->auth = true;
        s->auth_at = AUTH_LS;
        say(s, "CAP", "LS", "302");
    }
    if (user && pass) {
        size_t u = strlen(user);
        uint8_t plain[IRC_USER_MAX + IRC_PASS_MAX + 2];     // "\0" user "\0" password
        plain[0] = '\0';
        memcpy(plain + 1, user, u);
        plain[1 + u] = '\0';
        memcpy(plain + 2 + u, pass, n);
        encode(s->sasl, plain, 2 + u + n);
        wipe(plain, sizeof(plain));
    }
    say(s, "NICK", s->nick, NULL);
    const char *args[] = {s->wanted, "0", "*", s->wanted};
    if (queue(s, "USER", args, 4) != IRC_SENT)
        fail(s, "the login's lines don't fit", NULL);
    return s->st == IRC_S_LOGIN;
}

// "sasl" or "sasl=PLAIN,EXTERNAL" among the capabilities in `list`: 1 if PLAIN will do, -1 if it is
// there without PLAIN, 0 if it isn't there.
static int has_sasl(const char *list) {
    for (const char *p = list + strspn(list, " "); *p; p += strspn(p, " ")) {
        size_t n = strcspn(p, " ");
        if (n >= 4 && !strncmp(p, "sasl", 4) && (n == 4 || p[4] == '=')) {
            if (n <= 5)
                return 1;
            for (const char *m = p + 5; m < p + n;) {
                size_t k = strcspn(m, ", ");
                if (k == 5 && !strncmp(m, "PLAIN", 5))
                    return 1;
                m += k;
                if (*m == ',')
                    m++;
            }
            return -1;
        }
        p += n;
    }
    return 0;
}

static void on_cap(irc_session_t *s, const irc_msg_t *m) {
    if (!s->auth)
        return;
    const char *sub = m->arg[1], *list = m->arg[m->argc ? m->argc - 1 : 0];
    if (!strcmp(sub, "LS") && s->auth_at == AUTH_LS) {
        int sasl = has_sasl(list);
        if (sasl < 0) {
            fail(s, "the server takes no login with a password (SASL PLAIN)", NULL);
            return;
        }
        s->offered |= sasl > 0;
        if (m->argc > 3 && !strcmp(m->arg[2], "*"))
            return;                             // more of the list comes
        if (!s->offered) {
            fail(s, "the server takes no login with a password (SASL)", NULL);
            return;
        }
        s->auth_at = AUTH_REQ;
        say(s, "CAP", "REQ", "sasl");
    } else if (!strcmp(sub, "ACK") && s->auth_at == AUTH_REQ) {
        s->auth_at = AUTH_PLAIN;
        say(s, "AUTHENTICATE", "PLAIN", NULL);
    } else if (!strcmp(sub, "NAK") && s->auth_at == AUTH_REQ) {
        fail(s, "the server refused a login with a password (SASL)", NULL);
    }
}

static void on_authenticate(irc_session_t *s, const irc_msg_t *m) {
    if (s->auth_at != AUTH_PLAIN || strcmp(m->arg[0], "+") != 0)
        return;
    s->auth_at = AUTH_SENT;
    if (!s->sasl[0]) {
        s->login_due = true;
        return;
    }
    say(s, "AUTHENTICATE", s->sasl, NULL);
    wipe(s->sasl, sizeof(s->sasl));
}

// The nickname is taken: the same with one more '_', a few times.
static void nick_taken(irc_session_t *s) {
    if (++s->tries >= IRC_NICK_TRIES) {
        fail(s, "the nickname is taken, and so are the ones like it", NULL);
        return;
    }
    size_t n = strlen(s->wanted);
    if (n + s->tries > IRC_NICK_MAX)
        n = IRC_NICK_MAX - s->tries;
    memcpy(s->nick, s->wanted, n);
    memset(s->nick + n, '_', s->tries);
    s->nick[n + s->tries] = '\0';
    say(s, "NICK", s->nick, NULL);
}

static void on_login(irc_session_t *s, const irc_msg_t *m) {
    switch (m->num) {
    case 1:                                     // welcome
        if (s->auth && s->auth_at != AUTH_DONE) {
            fail(s, "the server didn't ask for the password", NULL);
            return;
        }
        s->st = IRC_S_READY;
        break;
    case 432:
        fail(s, "the server doesn't take that nickname", m->arg[m->argc ? m->argc - 1 : 0]);
        break;
    case 433:
    case 436:
    case 437:
        nick_taken(s);
        break;
    case 464:
    case 465:
        fail(s, "the server refused", m->arg[m->argc ? m->argc - 1 : 0]);
        break;
    case 902:
    case 904:
    case 905:
    case 906:
        if (s->auth)
            fail(s, "the login name or password was refused", m->arg[m->argc ? m->argc - 1 : 0]);
        break;
    case 903:
        if (s->auth && s->auth_at == AUTH_SENT) {
            s->auth_at = AUTH_DONE;
            say(s, "CAP", "END", NULL);
        }
        break;
    default:
        break;
    }
}

// --- the server's lines ----------------------------------------------------------------------------

static void take_nick(irc_session_t *s, const char *nick) {
    if (irc_target_ok(nick))
        strcpy(s->nick, nick);
}

static void on_line(irc_session_t *s, char *line) {
    irc_msg_t m;
    if (!irc_parse(line, &m))
        return;
    if (!strcmp(m.cmd, "PING")) {
        if (s->st == IRC_S_QUIT)
            return;                             // QUIT is the last thing we say
        strcpy(s->pong, m.arg[0]);
        s->pong_due = true;
        return;
    }
    if (!strcmp(m.cmd, "PONG"))
        return;                                 // heard, which is all it is for
    if (!strcmp(m.cmd, "CAP")) {
        if (s->st == IRC_S_LOGIN)
            on_cap(s, &m);
        return;
    }
    if (!strcmp(m.cmd, "AUTHENTICATE")) {
        if (s->st == IRC_S_LOGIN)
            on_authenticate(s, &m);
        return;
    }
    if (!strcmp(m.cmd, "ERROR")) {              // the server is about to close
        if (s->st != IRC_S_QUIT)
            fail(s, "the server closed the connection", m.arg[0]);
        return;
    }
    if (m.num == 1)
        take_nick(s, m.arg[0]);
    if (m.num == 5)
        for (unsigned i = 1; i < m.argc; i++)
            if (!strncmp(m.arg[i], "CASEMAPPING=", 12))
                s->ascii = strcmp(m.arg[i] + 12, "rfc1459") != 0;
    bool was_login = s->st == IRC_S_LOGIN;
    if (was_login)
        on_login(s, &m);
    // Our own change of nickname, once for the caller too: it sees the new name in s->nick.
    if (!strcmp(m.cmd, "NICK") && irc_session_is_me(s, m.source))
        take_nick(s, m.arg[0]);
    if ((s->st == IRC_S_LOGIN || s->st == IRC_S_READY) && s->on_message)
        s->on_message(s->ctx, &m);
}

// What came in, up to IRC_READ_MAX bytes and IRC_LINES_MAX lines: the rest waits in `got` and in
// the connection for the next step.
static void read_some(irc_session_t *s, uint32_t now_ms) {
    unsigned lines = 0;
    s->more = false;
    for (size_t bytes = 0; lines < IRC_LINES_MAX;) {
        if (s->got_at == s->got_len) {
            if (bytes >= IRC_READ_MAX)
                break;
            int n = s->io.read(s->io.ctx, s->got, sizeof(s->got));
            if (n < 0)
                fail(s, "the connection was closed", NULL);
            if (n <= 0)
                return;
            bytes += (size_t)n;
            s->got_at = 0;
            s->got_len = (size_t)n;
        }
        size_t used;
        bool line = irc_reader_feed(&s->in, s->got + s->got_at, s->got_len - s->got_at, &used);
        s->got_at += used;
        if (!line)
            continue;
        lines++;
        s->heard_ms = now_ms;                   // whole lines count, not bytes
        s->asked = s->ping_due = false;
        on_line(s, s->in.line);
        if (s->st == IRC_S_FAILED || s->st == IRC_S_DONE)
            return;
    }
    s->more = true;
}

static void check_time(irc_session_t *s, uint32_t now_ms) {
    if (s->st == IRC_S_LOGIN) {
        if (now_ms - s->started_ms >= IRC_LOGIN_MS)
            fail(s, "the login took too long", NULL);
    } else if (s->st == IRC_S_QUIT) {
        if (now_ms - s->asked_ms >= IRC_QUIT_MS)
            end(s, IRC_S_DONE);
    } else if (s->st == IRC_S_READY) {
        if (s->asked && now_ms - s->asked_ms >= IRC_ANSWER_MS) {
            fail(s, "the server doesn't answer", NULL);
        } else if (!s->asked && now_ms - s->heard_ms >= IRC_SILENT_MS) {
            s->asked = s->ping_due = true;
            s->asked_ms = now_ms;
        }
    }
}

irc_state_t irc_session_step(irc_session_t *s, uint32_t now_ms) {
    if (s->st != IRC_S_DONE && s->st != IRC_S_FAILED)
        read_some(s, now_ms);
    if (s->st != IRC_S_DONE && s->st != IRC_S_FAILED)
        check_time(s, now_ms);
    if (s->st != IRC_S_DONE && s->st != IRC_S_FAILED)
        send_some(s, now_ms);
    return s->st;
}

void irc_session_quit(irc_session_t *s, const char *why, uint32_t now_ms) {
    if (s->st == IRC_S_LOGIN)
        end(s, IRC_S_DONE);
    if (s->st != IRC_S_READY)
        return;
    s->queue_len = 0;                           // what waits isn't sent any more
    s->pong_due = s->ping_due = false;
    const char *args[] = {why};
    if (queue(s, "QUIT", args, why && *why ? 1 : 0) != IRC_SENT)
        queue(s, "QUIT", NULL, 0);
    s->st = IRC_S_QUIT;
    s->asked_ms = now_ms;
}
