// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One SMTP submission session (see smtp.h).

#include "proto/smtp.h"

#include <stdio.h>
#include <string.h>

#include "proto/mime_enc.h"

static void wipe(void *p, size_t n) {
    volatile uint8_t *v = p;
    while (n--)
        *v++ = 0;
}

static void wipe_secrets(smtp_t *s) {
    wipe(s->sasl, sizeof(s->sasl));
    wipe(s->sasl2, sizeof(s->sasl2));
    wipe(s->login_user, sizeof(s->login_user));
    s->sasl_len = s->sasl2_len = 0;
    s->login_due = SMTP_LOGIN_NONE;
}

static void fail(smtp_t *s, const char *what, const char *detail) {
    if (s->st == SMTP_S_FAILED)
        return;
    if (s->dot_out && s->outcome != SMTP_SENT)
        s->outcome = SMTP_MAYBE_SENT;
    s->st = SMTP_S_FAILED;
    if (detail && detail[0])
        snprintf(s->error, sizeof(s->error), "%s: %s", what, detail);
    else
        snprintf(s->error, sizeof(s->error), "%s", what);
    wipe_secrets(s);
    wipe(s->out, sizeof(s->out));
    s->out_len = s->out_pos = 0;
}

// An address the engine will put between '<' and '>': printable ASCII, no space, '<' or '>',
// 1-254 bytes. (The draft parser's grammar is narrower; this is the engine's own floor.)
static bool addr_ok(const char *a) {
    size_t n = 0;
    for (; a[n]; n++)
        if (a[n] <= ' ' || a[n] > '~' || a[n] == '<' || a[n] == '>')
            return false;
    return n >= 1 && n <= SMTP_ADDR_MAX;
}

// A host name for EHLO: letters, digits, '-' and '.', 1-253.
static bool domain_ok(const char *d) {
    size_t n = 0;
    for (; d[n]; n++) {
        char c = d[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.'))
            return false;
    }
    return n >= 1 && n <= 253;
}

// --- output --------------------------------------------------------------------------------------

static bool out_busy(const smtp_t *s) {
    return s->out_pos < s->out_len || s->login_due;
}

bool smtp_sending(const smtp_t *s) {
    return out_busy(s) || s->st == SMTP_S_BODY;
}

// Queue one command line: the pieces given (NULL ones skipped) and CRLF. Ours only: what goes in
// was checked.
static bool queue(smtp_t *s, const char *a, const char *b, const char *c, const char *d) {
    if (out_busy(s)) {
        fail(s, "a command was queued over one not yet sent", NULL);
        return false;
    }
    const char *parts[] = {a, b, c, d};
    size_t n = 0;
    for (size_t i = 0; i < 4; i++) {
        size_t k = parts[i] ? strlen(parts[i]) : 0;
        if (n + k + 2 > SMTP_LINE_MAX) {
            fail(s, "a command didn't fit", NULL);
            return false;
        }
        memcpy(s->out + n, parts[i] ? parts[i] : "", k);
        n += k;
    }
    memcpy(s->out + n, "\r\n", 2);
    s->out_len = n + 2;
    s->out_pos = 0;
    return true;
}

static void flush_out(smtp_t *s, uint32_t now_ms) {
    while (s->st != SMTP_S_FAILED && s->out_pos < s->out_len) {
        int w = s->io.write(s->io.ctx, s->out + s->out_pos, s->out_len - s->out_pos);
        if (w < 0) {
            fail(s, "the connection failed", NULL);
            return;
        }
        if (w == 0)
            return;
        s->out_pos += (size_t)w;
        if (s->st == SMTP_S_BODY || s->st == SMTP_S_DOT) {
            s->last_ms = now_ms;            // the message moving is not the server's silence
            s->wait_ms = now_ms;
        }
        if (s->dot_at != SIZE_MAX && s->out_pos > s->dot_at)
            s->dot_out = true;
    }
    if (s->st != SMTP_S_FAILED && s->out_len && s->out_pos == s->out_len) {
        wipe(s->out, sizeof(s->out));       // an AUTH line held a secret
        s->out_len = s->out_pos = 0;
        s->dot_at = SIZE_MAX;
    }
}

static void flush(smtp_t *s, uint32_t now_ms) {
    flush_out(s, now_ms);
    if (s->st == SMTP_S_FAILED || !s->login_due || s->out_len)
        return;
    int r = s->login(s->io.ctx, s->login_due);
    if (r < 0)
        fail(s, "the login couldn't be sent", NULL);
    if (r <= 0)
        return;
    s->login_due = SMTP_LOGIN_NONE;
    if (queue(s, NULL, NULL, NULL, NULL))   // its line's end
        flush_out(s, now_ms);
}

// --- the message ---------------------------------------------------------------------------------

static void put(smtp_t *s, uint8_t c) {
    s->out[s->out_len++] = c;
}

// The next chunk of the message into out: CRLF line ends, a '.' at a line start doubled. At its
// end, the source's check, then CRLF if the message didn't end in one, and the final dot.
static void pump(smtp_t *s) {
    uint8_t chunk[SMTP_CHUNK];
    int got = s->body.read(s->body.ctx, chunk, sizeof(chunk));
    if (got < 0) {
        fail(s, "the message can't be read", NULL);
        return;
    }
    s->out_len = s->out_pos = 0;
    // At most 2 bytes out per byte in, on average (a CR's LF comes after a 1-byte CR), so a
    // chunk and the end fit SMTP_OUT_MAX.
    for (int i = 0; i < got; i++) {
        uint8_t c = chunk[i];
        if (s->prev == '\r' && c != '\n') {
            put(s, '\n');                   // a bare CR ends its line
            s->line_start = true;
        }
        if (c == '\n' && s->prev != '\r')
            put(s, '\r');                   // a bare LF too
        if (s->line_start && c == '.')
            put(s, '.');                    // dot-stuffing (RFC 5321 §4.5.2)
        put(s, c);
        s->line_start = c == '\n';
        s->prev = c;
    }
    wipe(chunk, sizeof(chunk));
    if (got > 0)
        return;
    // The end of the message: is it still the one confirmed?
    const char *why = s->body.check ? s->body.check(s->body.ctx) : NULL;
    if (why) {
        fail(s, "not sent", why);           // no dot: the server drops what it has
        return;
    }
    if (s->prev != '\n') {                  // the last line ended
        if (s->prev != '\r')
            put(s, '\r');
        put(s, '\n');
    }
    s->dot_at = s->out_len;
    memcpy(s->out + s->out_len, ".\r\n", 3);
    s->out_len += 3;
    s->st = SMTP_S_DOT;
}

// --- replies -------------------------------------------------------------------------------------

static bool kw_is(const char *t, size_t n, const char *kw) {
    size_t k = strlen(kw);
    if (n != k)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = t[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (c != kw[i])
            return false;
    }
    return true;
}

// EHLO's lines after the first: the extensions (RFC 5321 §4.1.1.1).
static void on_line(void *ctx, unsigned code, const char *text, bool last) {
    smtp_t *s = ctx;
    (void)last;
    if (s->st != SMTP_S_EHLO || code != 250 || s->ehlo_lines++ == 0)
        return;
    const char *p = text;
    size_t n = strcspn(p, " =");
    bool auth = kw_is(p, n, "AUTH");
    if (kw_is(p, n, "SIZE")) {
        s->caps |= SMTP_CAP_SIZE;
        uint32_t v = 0;
        bool digits = false;
        for (p += n; *p == ' '; p++) {
        }
        for (; *p >= '0' && *p <= '9' && v <= 400000000u; p++) {
            v = v * 10 + (uint32_t)(*p - '0');
            digits = true;
        }
        if (digits)
            s->size_max = v;
        return;
    }
    if (!auth)
        return;
    for (p += n; *p; ) {
        while (*p == ' ' || *p == '=')
            p++;
        size_t m = strcspn(p, " ");
        if (kw_is(p, m, "PLAIN"))
            s->caps |= SMTP_CAP_AUTH_PLAIN;
        else if (kw_is(p, m, "LOGIN"))
            s->caps |= SMTP_CAP_AUTH_LOGIN;
        p += m;
    }
}

static void send_ehlo(smtp_t *s, const char *name) {
    s->caps = 0;
    s->size_max = 0;
    s->ehlo_lines = 0;
    if (queue(s, "EHLO ", name, NULL, NULL))
        s->st = SMTP_S_EHLO;
}

static void start_auth(smtp_t *s) {
    if (s->caps & SMTP_CAP_AUTH_PLAIN) {
        if (!queue(s, "AUTH PLAIN ", s->sasl, NULL, NULL))
            return;
        s->st = SMTP_S_AUTH;
        if (s->login) {
            s->out_len -= 2;                // login() goes on with the line
            s->login_due = SMTP_LOGIN_PLAIN;
        }
    } else if (s->caps & SMTP_CAP_AUTH_LOGIN) {
        if (queue(s, "AUTH LOGIN", NULL, NULL, NULL))
            s->st = SMTP_S_AUTH_LOGIN;
    } else {
        fail(s, "the server offers no password login", NULL);
    }
}

// The message is over without being sent (refused): RSET, then READY.
static void refused(smtp_t *s) {
    s->outcome = SMTP_NOT_SENT;
    s->refused_at = s->st;
    if (queue(s, "RSET", NULL, NULL, NULL))
        s->st = SMTP_S_RSET;
}

static void next_rcpt(smtp_t *s) {
    if (s->rcpt_i < s->env.nrcpt) {
        if (queue(s, "RCPT TO:<", s->env.rcpt[s->rcpt_i], ">", NULL))
            s->st = SMTP_S_RCPT;
    } else if (queue(s, "DATA", NULL, NULL, NULL)) {
        s->st = SMTP_S_DATA;
    }
}

static void on_reply(smtp_t *s, unsigned code) {
    if (s->st != SMTP_S_RSET && s->st != SMTP_S_QUIT) {
        s->code = code;                     // a refusal's code and text outlive RSET's 250
        memcpy(s->text, s->r.text, sizeof(s->text));
    }
    if (code == 421 && s->st != SMTP_S_QUIT) {
        fail(s, "the server is closing the connection", s->r.text);
        return;
    }
    if (out_busy(s) && s->st != SMTP_S_BODY) {
        fail(s, "the server answered before the command had been sent", NULL);
        return;
    }
    switch (s->st) {
    case SMTP_S_GREETING:
        if (code == 220)
            send_ehlo(s, SMTP_EHLO_LITERAL);
        else
            fail(s, "the server refused the connection", s->text);
        break;
    case SMTP_S_EHLO:
        if (code == 250)
            start_auth(s);
        else if (code == 501 && !s->ehlo_again) {
            s->ehlo_again = true;           // a loopback literal refused: the From domain
            send_ehlo(s, s->domain);
        } else
            fail(s, "the server refused EHLO", s->text);
        break;
    case SMTP_S_AUTH_LOGIN:
        if (code == 334 && queue(s, s->login_user, NULL, NULL, NULL))
            s->st = SMTP_S_AUTH_USER;
        else
            fail(s, "the server refused AUTH LOGIN", s->text);
        break;
    case SMTP_S_AUTH_USER:
        if (code == 334 && s->login) {
            s->login_due = SMTP_LOGIN_PASSWORD;
            s->st = SMTP_S_AUTH;
        } else if (code == 334 && queue(s, s->sasl2, NULL, NULL, NULL))
            s->st = SMTP_S_AUTH;
        else
            fail(s, "login refused (the app password may have been revoked)", s->text);
        break;
    case SMTP_S_AUTH:
        if (code == 235) {
            wipe_secrets(s);
            s->st = SMTP_S_READY;
        } else if (code == 535 || code == 534 || code == 454) {
            fail(s, "login refused (the app password may have been revoked)", s->text);
        } else {
            fail(s, "the login failed", s->text);
        }
        break;
    case SMTP_S_MAIL:
        if (code == 250)
            next_rcpt(s);
        else
            refused(s);                     // refused = -1: the sender
        break;
    case SMTP_S_RCPT:
        if (code == 250 || code == 251) {
            s->rcpt_i++;
            next_rcpt(s);
        } else {
            s->refused = (int)s->rcpt_i;
            refused(s);
        }
        break;
    case SMTP_S_DATA:
        if (code == 354) {
            s->st = SMTP_S_BODY;
            s->prev = '\n';
            s->line_start = true;
        } else {
            refused(s);
        }
        break;
    case SMTP_S_BODY:
        // The server spoke in the middle of the message: it gave up on it. No dot went out.
        s->outcome = SMTP_NOT_SENT;
        fail(s, "the server stopped the message", s->text);
        break;
    case SMTP_S_DOT:
        // 2xx: taken. 4xx/5xx: refused, nothing sent. Anything else answers nothing about
        // the message: the session fails, and with the dot out that's "maybe sent".
        if (code / 100 == 2 || code / 100 == 4 || code / 100 == 5) {
            s->outcome = code / 100 == 2 ? SMTP_SENT : SMTP_NOT_SENT;
            if (s->outcome == SMTP_NOT_SENT)
                s->refused_at = SMTP_S_DOT;
            s->dot_out = false;
            s->st = SMTP_S_READY;
        } else {
            fail(s, "an answer to the message that says neither yes nor no", s->text);
        }
        break;
    case SMTP_S_RSET:
        if (code / 100 == 2)
            s->st = SMTP_S_READY;
        else
            fail(s, "the server refused RSET", s->text);
        break;
    case SMTP_S_QUIT:
        s->st = SMTP_S_DONE;
        break;
    case SMTP_S_READY:
    case SMTP_S_DONE:
    case SMTP_S_FAILED:
        fail(s, "the server said something unasked", s->text);
        break;
    }
}

// --- the session ---------------------------------------------------------------------------------

static void start(smtp_t *s, const mail_io_t *io, uint32_t now_ms) {
    memset(s, 0, sizeof(*s));
    smtp_reply_init(&s->r, on_line, s);
    s->io = *io;
    s->st = SMTP_S_GREETING;
    s->last_ms = s->start_ms = now_ms;
    s->wait_ms = now_ms;
    s->refused = -1;
    s->dot_at = SIZE_MAX;
}

bool smtp_start(smtp_t *s, const mail_io_t *io, const char *user, const char *password, size_t n,
                const char *domain, uint32_t now_ms) {
    start(s, io, now_ms);
    size_t u = strlen(user);
    if (u == 0 || u > MAIL_USER_MAX || n == 0 || n > MAIL_PASSWORD_MAX ||
        memchr(password, '\0', n) || !domain_ok(domain)) {
        fail(s, "the credentials can't be sent", NULL);
        return false;
    }
    snprintf(s->domain, sizeof(s->domain), "%s", domain);
    uint8_t plain[2 + MAIL_USER_MAX + MAIL_PASSWORD_MAX];
    plain[0] = '\0';
    memcpy(plain + 1, user, u);
    plain[1 + u] = '\0';
    memcpy(plain + 2 + u, password, n);
    // PLAIN's line, kept until the server says which mechanism; LOGIN's two lines if it's LOGIN
    // (made now too: the password isn't kept anywhere else).
    s->sasl_len = mime_b64_encode(plain, 2 + u + n, s->sasl, sizeof(s->sasl));
    s->sasl2_len = mime_b64_encode(plain + 2 + u, n, s->sasl2, sizeof(s->sasl2));
    size_t lu = mime_b64_encode(plain + 1, u, s->login_user, sizeof(s->login_user));
    wipe(plain, sizeof(plain));
    if (!s->sasl_len || !s->sasl2_len || !lu) {
        fail(s, "the credentials can't be sent", NULL);
        return false;
    }
    return true;
}

bool smtp_start_greeted(smtp_t *s, const mail_io_t *io, const char *user, const char *password,
                        size_t n, const char *domain, uint32_t now_ms) {
    if (!smtp_start(s, io, user, password, n, domain, now_ms))
        return false;
    send_ehlo(s, SMTP_EHLO_LITERAL);
    return s->st != SMTP_S_FAILED;
}

bool smtp_start_login(smtp_t *s, const mail_io_t *io, const char *user,
                      int (*login)(void *ctx, smtp_login_t what), const char *domain, bool greeted,
                      uint32_t now_ms) {
    start(s, io, now_ms);
    size_t u = strlen(user);
    if (u == 0 || u > MAIL_USER_MAX || !domain_ok(domain) ||
        !mime_b64_encode((const uint8_t *)user, u, s->login_user, sizeof(s->login_user))) {
        fail(s, "the credentials can't be sent", NULL);
        return false;
    }
    s->login = login;
    snprintf(s->domain, sizeof(s->domain), "%s", domain);
    if (greeted)
        send_ehlo(s, SMTP_EHLO_LITERAL);
    return s->st != SMTP_S_FAILED;
}

static bool waiting(const smtp_t *s) {
    return s->st != SMTP_S_READY && s->st != SMTP_S_DONE && s->st != SMTP_S_FAILED;
}

smtp_state_t smtp_step(smtp_t *s, uint32_t now_ms) {
    if (s->st == SMTP_S_DONE || s->st == SMTP_S_FAILED)
        return s->st;
    flush(s, now_ms);
    // The message: more of it once what was queued has gone.
    size_t taken = 0;
    while (s->st == SMTP_S_BODY && !out_busy(s) && taken < SMTP_STEP_BYTES) {
        pump(s);
        taken += SMTP_CHUNK;
        flush(s, now_ms);
    }
    char buf[256];
    size_t got = 0;
    while (s->st != SMTP_S_FAILED && s->st != SMTP_S_DONE && got < SMTP_READ_MAX) {
        int r = s->io.read(s->io.ctx, (uint8_t *)buf, sizeof(buf));
        if (r > (int)sizeof(buf))
            r = -1;                         // a transport that broke its contract
        if (r < 0) {
            if (s->st == SMTP_S_QUIT)
                s->st = SMTP_S_DONE;        // closed after QUIT: done
            else if (s->st == SMTP_S_DOT)
                fail(s, "the connection closed before the server confirmed the message", NULL);
            else
                fail(s, "the connection closed", NULL);
            break;
        }
        if (r == 0)
            break;
        s->last_ms = now_ms;
        got += (size_t)r;
        size_t i = 0;
        while (i < (size_t)r && s->st != SMTP_S_FAILED && s->st != SMTP_S_DONE) {
            i += smtp_reply_feed(&s->r, buf + i, (size_t)r - i);
            if (s->r.failed) {
                fail(s, "the server's reply can't be read", s->r.why);
                break;
            }
            unsigned code = smtp_reply_take(&s->r);
            if (code) {
                s->wait_ms = now_ms;        // a reply in: the next one's wait starts
                on_reply(s, code);
            }
        }
        flush(s, now_ms);
    }
    wipe(buf, sizeof(buf));
    if (waiting(s)) {
        uint32_t limit = s->st == SMTP_S_DOT ? SMTP_DOT_TIMEOUT_MS : SMTP_TIMEOUT_MS;
        if (now_ms - s->last_ms > limit)
            fail(s, s->st == SMTP_S_DOT ? "no answer after the message was sent"
                                        : "the server didn't answer in time", NULL);
        // A reply is a line or a few: one trickling in a byte at a time never goes silent, so
        // the same limit holds for the whole reply too (#532, audit F139).
        else if (now_ms - s->wait_ms > limit)
            fail(s, "the server's reply came too slowly", NULL);
        else if (s->st < SMTP_S_READY && now_ms - s->start_ms > SMTP_LOGIN_MS)
            fail(s, "the login took too long", NULL);
    }
    return s->st;
}

bool smtp_send(smtp_t *s, const smtp_envelope_t *env, const smtp_body_t *body, uint32_t now_ms) {
    if (s->st != SMTP_S_READY) {
        if (s->st != SMTP_S_FAILED)         // a failure's own reason stays
            snprintf(s->error, sizeof(s->error), "the session isn't ready");
        return false;
    }
    if (!env->from || !addr_ok(env->from) || env->nrcpt == 0 || env->nrcpt > SMTP_RCPT_MAX) {
        snprintf(s->error, sizeof(s->error), "the envelope isn't valid");
        return false;
    }
    for (unsigned i = 0; i < env->nrcpt; i++)
        if (!env->rcpt[i] || !addr_ok(env->rcpt[i])) {
            snprintf(s->error, sizeof(s->error), "the envelope isn't valid");
            return false;
        }
    if (s->size_max && env->size > s->size_max) {
        snprintf(s->error, sizeof(s->error),
                 "the message (%lu KB) is larger than the server takes (%lu KB)",
                 (unsigned long)(env->size >> 10), (unsigned long)(s->size_max >> 10));
        return false;
    }
    s->env = *env;
    for (unsigned i = 0; i < env->nrcpt; i++)
        s->rcpt[i] = env->rcpt[i];          // the caller's array may be on a frame that's gone
    s->env.rcpt = s->rcpt;
    s->body = *body;
    s->rcpt_i = 0;
    s->refused = -1;
    s->refused_at = SMTP_S_READY;
    s->code = 0;
    s->text[0] = '\0';
    s->outcome = SMTP_NOT_SENT;
    s->dot_out = false;
    s->dot_at = SIZE_MAX;
    s->error[0] = '\0';
    char size[24] = "";
    if (s->caps & SMTP_CAP_SIZE)
        snprintf(size, sizeof(size), " SIZE=%lu", (unsigned long)env->size);
    if (!queue(s, "MAIL FROM:<", env->from, ">", size))
        return false;
    s->st = SMTP_S_MAIL;
    s->last_ms = now_ms;
    s->wait_ms = now_ms;
    flush(s, now_ms);
    return true;
}

void smtp_quit(smtp_t *s, uint32_t now_ms) {
    if (s->st != SMTP_S_READY)
        return;
    if (queue(s, "QUIT", NULL, NULL, NULL)) {
        s->st = SMTP_S_QUIT;
        s->last_ms = now_ms;
        s->wait_ms = now_ms;
        flush(s, now_ms);
    }
}

void smtp_abort(smtp_t *s) {
    fail(s, "stopped", NULL);
}

smtp_outcome_t smtp_outcome(const smtp_t *s) {
    return s->outcome;
}

int smtp_refused(const smtp_t *s) {
    return s->refused;
}

unsigned smtp_code(const smtp_t *s) {
    return s->code;
}

smtp_state_t smtp_refused_at(const smtp_t *s) {
    return s->refused_at;
}

const char *smtp_text(const smtp_t *s) {
    return s->text;
}

const char *smtp_error(const smtp_t *s) {
    return s->error;
}
