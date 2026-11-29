// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One IMAP session (see session.h).

#include "mail/session.h"

#include <stdio.h>
#include <string.h>

static void wipe(void *p, size_t n) {
    volatile uint8_t *v = p;
    while (n--)
        *v++ = 0;
}

static void fail(mail_session_t *s, const char *what, const char *detail) {
    if (s->st == MAIL_S_FAILED)
        return;
    s->st = MAIL_S_FAILED;
    if (detail && detail[0])
        snprintf(s->error, sizeof(s->error), "%s: %s", what, detail);
    else
        snprintf(s->error, sizeof(s->error), "%s", what);
    wipe(s->sasl, sizeof(s->sasl));
    wipe(s->out, sizeof(s->out));
    s->out_len = s->out_pos = 0;
}

// Someone else's text, kept printable: anything outside ' '..'~' becomes '?'.
static void keep_text(char *out, size_t cap, const char *in) {
    size_t i = 0;
    for (; in[i] && i + 1 < cap; i++)
        out[i] = (in[i] >= ' ' && in[i] <= '~') ? in[i] : '?';
    out[i] = '\0';
}

static bool word_is(const char *w, size_t n, const char *name) {
    size_t k = strlen(name);
    if (n != k)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = w[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (c != name[i])
            return false;
    }
    return true;
}

static unsigned cap_bit(const char *w, size_t n) {
    static const struct {
        const char *name;
        unsigned bit;
    } caps[] = {
        {"IMAP4REV1", MAIL_CAP_IMAP4REV1},   {"IMAP4REV2", MAIL_CAP_IMAP4REV1},
        {"AUTH=PLAIN", MAIL_CAP_AUTH_PLAIN}, {"SASL-IR", MAIL_CAP_SASL_IR},
        {"LOGINDISABLED", MAIL_CAP_LOGINDISABLED}, {"LITERAL+", MAIL_CAP_LITERALPLUS},
        {"IDLE", MAIL_CAP_IDLE},             {"UIDPLUS", MAIL_CAP_UIDPLUS},
        {"MOVE", MAIL_CAP_MOVE},             {"SPECIAL-USE", MAIL_CAP_SPECIAL_USE},
        {"CONDSTORE", MAIL_CAP_CONDSTORE},
    };
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++)
        if (word_is(w, n, caps[i].name))
            return caps[i].bit;
    return 0;
}

// The words of a [CAPABILITY ...] code (args: what follows the name), replacing what was known.
static void caps_from_code(mail_session_t *s, const char *args) {
    s->caps = 0;
    while (*args) {
        size_t n = strcspn(args, " ");
        s->caps |= cap_bit(args, n);
        args += n;
        while (*args == ' ')
            args++;
    }
    s->caps_known = true;
    s->caps_fresh = true;
}

// --- the parser's calls --------------------------------------------------------------------------

static void on_status(void *ctx, const char *tag, imap_status_t st, const char *code, bool code_cut,
                      const char *text) {
    mail_session_t *s = ctx;
    const char *args;
    if (imap_code_is(code, "ALERT", &args))
        keep_text(s->alert, sizeof(s->alert), text);
    bool capa = imap_code_is(code, "CAPABILITY", &args) && !code_cut;
    if (!tag[0]) {
        if (st == IMAP_BYE) {
            s->bye = true;
            if (s->st != MAIL_S_LOGOUT) {
                keep_text(s->text, sizeof(s->text), text);
                fail(s, s->greeted ? "the server ended the session"
                                   : "the server refused the connection", s->text);
            }
            return;
        }
        if (!s->greeted && s->st == MAIL_S_GREETING) {
            if (st == IMAP_PREAUTH) {
                // Logged in without a password: nothing about the account would be checked.
                fail(s, "the server logged in without asking for the password (PREAUTH); not "
                     "supported", NULL);
                return;
            }
            if (st != IMAP_OK) {
                fail(s, "the server's greeting isn't OK", NULL);
                return;
            }
            s->greeted = true;
            if (capa)
                caps_from_code(s, args);
        }
        return;                         // other untagged OK/NO/BAD: information only
    }
    if (!s->tag[0] || strcmp(tag, s->tag) != 0) {
        fail(s, "the server answered a command that wasn't sent", NULL);
        return;
    }
    s->done = true;
    s->done_st = st;
    s->tag[0] = '\0';
    keep_text(s->text, sizeof(s->text), text);
    if (capa && st == IMAP_OK)
        caps_from_code(s, args);
}

static void on_cont(void *ctx, const char *text) {
    (void)text;
    ((mail_session_t *)ctx)->cont = true;
}

static void on_capability(void *ctx, const char *cap) {
    mail_session_t *s = ctx;
    s->caps |= cap_bit(cap, strlen(cap));
}

static const imap_handler_t handler = {
    .status = on_status,
    .cont = on_cont,
    .capability = on_capability,
};

// --- sending -------------------------------------------------------------------------------------

// Queue a command with no arguments, or with one raw argument (ours: printable ASCII).
// A server that answers before what we sent has all gone out (the transport took only part of
// it): the stream would be garbled, and part of the credentials could be left in the buffer.
static bool output_pending(mail_session_t *s) {
    if (s->out_pos >= s->out_len)
        return false;
    fail(s, "the server answered before the command had been sent", NULL);
    return true;
}

static bool send_cmd(mail_session_t *s, const char *name, const char *arg) {
    if (output_pending(s))
        return false;
    imap_cmd_t c;
    char tag[IMAP_TAG_MAX + 1];
    snprintf(tag, sizeof(tag), "a%u", ++s->tagn);
    imap_cmd_start(&c, (char *)s->out, sizeof(s->out), false, tag, name);
    if (arg)
        imap_cmd_raw(&c, arg);
    size_t n = imap_cmd_end(&c);
    if (n == 0) {
        fail(s, "a command didn't fit", NULL);
        return false;
    }
    s->out_len = n;
    s->out_pos = 0;
    memcpy(s->tag, tag, sizeof(tag));
    s->done = false;
    s->cont = false;
    return true;
}

static void queue_line(mail_session_t *s, const char *line, size_t n) {
    if (output_pending(s))
        return;
    memcpy(s->out, line, n);
    memcpy(s->out + n, "\r\n", 2);
    s->out_len = n + 2;
    s->out_pos = 0;
}

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64(const uint8_t *in, size_t n, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n)
            v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n)
            v |= in[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

static void start_auth(mail_session_t *s) {
    if (!(s->caps & MAIL_CAP_IMAP4REV1)) {
        fail(s, "the server isn't an IMAP4rev1 server", NULL);
        return;
    }
    if (s->caps & MAIL_CAP_LOGINDISABLED) {
        fail(s, "the server refuses logins on this connection (LOGINDISABLED)", NULL);
        return;
    }
    if (!(s->caps & MAIL_CAP_AUTH_PLAIN)) {
        fail(s, "the server doesn't offer password login (AUTH=PLAIN)", NULL);
        return;
    }
    s->caps_fresh = false;
    if (s->caps & MAIL_CAP_SASL_IR) {
        char arg[16 + sizeof(s->sasl)];
        snprintf(arg, sizeof(arg), "PLAIN %s", s->sasl);
        bool ok = send_cmd(s, "AUTHENTICATE", arg);
        wipe(arg, sizeof(arg));
        wipe(s->sasl, sizeof(s->sasl));
        s->sasl_sent = true;
        if (!ok)
            return;
    } else if (!send_cmd(s, "AUTHENTICATE", "PLAIN")) {
        return;
    }
    s->st = MAIL_S_AUTH;
}

// Write what is queued. Once it has all gone, the buffer is wiped (it may hold the credentials).
static void flush(mail_session_t *s) {
    while (s->out_pos < s->out_len) {
        int w = s->io.write(s->io.ctx, s->out + s->out_pos, s->out_len - s->out_pos);
        if (w < 0) {
            fail(s, "the connection failed while sending", NULL);
            return;
        }
        if (w == 0)
            return;
        s->out_pos += (size_t)w > s->out_len - s->out_pos ? s->out_len - s->out_pos : (size_t)w;
    }
    if (s->out_len) {
        wipe(s->out, sizeof(s->out));
        s->out_len = s->out_pos = 0;
    }
}

// --- the state machine ---------------------------------------------------------------------------

bool mail_session_start(mail_session_t *s, const mail_io_t *io, const char *user,
                        const char *password, size_t n, uint32_t now_ms) {
    memset(s, 0, sizeof(*s));
    imap_init(&s->p, &handler, s);
    s->io = *io;
    s->st = MAIL_S_GREETING;
    s->last_ms = s->start_ms = now_ms;
    size_t u = strlen(user);
    if (u == 0 || u > MAIL_USER_MAX || n == 0 || n > MAIL_PASSWORD_MAX ||
        memchr(password, '\0', n)) {
        fail(s, "the user name or password can't be sent", NULL);
        return false;
    }
    uint8_t plain[2 + MAIL_USER_MAX + MAIL_PASSWORD_MAX];
    plain[0] = '\0';                    // no authorization identity: the user's own
    memcpy(plain + 1, user, u);
    plain[1 + u] = '\0';
    memcpy(plain + 2 + u, password, n);
    s->sasl_len = base64(plain, 2 + u + n, s->sasl);
    wipe(plain, sizeof(plain));
    return true;
}

static void after_events(mail_session_t *s) {
    if ((s->done || s->cont) && output_pending(s))
        return;                         // an answer to a command not yet sent whole
    switch (s->st) {
    case MAIL_S_GREETING:
        if (!s->greeted)
            return;
        if (s->caps_known)
            start_auth(s);
        else if (send_cmd(s, "CAPABILITY", NULL))
            s->st = MAIL_S_CAPA;
        return;
    case MAIL_S_CAPA:
        if (!s->done)
            return;
        if (s->done_st != IMAP_OK) {
            fail(s, "CAPABILITY failed", s->text);
            return;
        }
        s->caps_known = true;
        if (s->logged_in)
            s->st = MAIL_S_READY;
        else
            start_auth(s);
        return;
    case MAIL_S_AUTH:
        if (s->cont && !s->done) {
            s->cont = false;
            if (s->sasl_sent) {
                // A second challenge: PLAIN has none. Cancel (RFC 3501 §6.2.2) and give up.
                queue_line(s, "*", 1);
                return;
            }
            queue_line(s, s->sasl, s->sasl_len);
            wipe(s->sasl, sizeof(s->sasl));
            s->sasl_sent = true;
            return;
        }
        if (!s->done)
            return;
        wipe(s->sasl, sizeof(s->sasl));
        if (s->done_st == IMAP_OK) {
            s->logged_in = true;
            // What the server offers may change at login; without a [CAPABILITY] code in its
            // answer, ask again so the work sees what holds now.
            if (s->caps_fresh)
                s->st = MAIL_S_READY;
            else if (send_cmd(s, "CAPABILITY", NULL)) {
                s->caps = 0;
                s->st = MAIL_S_CAPA;
            }
            return;
        }
        fail(s, s->done_st == IMAP_NO ? "login refused" : "the server rejected the login command",
             s->text);
        return;
    case MAIL_S_LOGOUT:
        if (s->done)
            s->st = MAIL_S_DONE;
        return;
    case MAIL_S_READY:
        if (s->done || s->cont)
            fail(s, "the server sent an answer to nothing", NULL);
        return;
    case MAIL_S_DONE:
    case MAIL_S_FAILED:
        return;
    }
}

mail_state_t mail_session_step(mail_session_t *s, uint32_t now_ms) {
    if (s->st == MAIL_S_DONE || s->st == MAIL_S_FAILED)
        return s->st;
    flush(s);
    uint8_t buf[256];
    size_t got = 0;
    while (s->st != MAIL_S_FAILED && s->st != MAIL_S_DONE && got < MAIL_SESSION_READ_MAX) {
        int r = s->io.read(s->io.ctx, buf, sizeof(buf));
        if (r < 0) {
            if (s->st == MAIL_S_LOGOUT && s->bye)
                s->st = MAIL_S_DONE;    // closed after its BYE: a clean logout
            else
                fail(s, "the server closed the connection", NULL);
            break;
        }
        if (r == 0)
            break;
        s->last_ms = now_ms;
        got += (size_t)r;
        if (!imap_feed(&s->p, buf, (size_t)r)) {
            fail(s, "the server's answer can't be read", imap_why(&s->p));
            break;
        }
        after_events(s);
        flush(s);
    }
    wipe(buf, sizeof(buf));
    bool waiting = s->st != MAIL_S_FAILED && s->st != MAIL_S_DONE && s->st != MAIL_S_READY;
    if (waiting && (uint32_t)(now_ms - s->last_ms) > MAIL_SESSION_TIMEOUT_MS)
        fail(s, "no answer from the server", "timed out");
    // A server that drips a byte at a time never goes silent: the login has a deadline of its own.
    else if (waiting && !s->logged_in && (uint32_t)(now_ms - s->start_ms) > MAIL_SESSION_LOGIN_MS)
        fail(s, "the login took too long", "timed out");
    return s->st;
}

void mail_session_logout(mail_session_t *s, uint32_t now_ms) {
    if (s->st != MAIL_S_READY)
        return;
    s->last_ms = now_ms;
    if (send_cmd(s, "LOGOUT", NULL))
        s->st = MAIL_S_LOGOUT;
}

const char *mail_session_error(const mail_session_t *s) {
    return s->error;
}

const char *mail_session_alert(const mail_session_t *s) {
    return s->alert;
}

unsigned mail_session_caps(const mail_session_t *s) {
    return s->caps;
}

void mail_session_wipe(mail_session_t *s) {
    wipe(s, sizeof(*s));
}
