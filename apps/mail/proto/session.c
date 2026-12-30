// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One IMAP session (see session.h).

#include "proto/session.h"

#include "proto/mime_enc.h"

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
    s->login_due = false;
    wipe(s->rest, sizeof(s->rest));
    s->rest_len = s->rest_pos = 0;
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
        if (s->work && s->work->status && (s->st == MAIL_S_READY || s->st == MAIL_S_BUSY))
            s->work->status(s->work_ctx, tag, st, code, code_cut, text);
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

// Untagged data for the caller's work.
#define WORK(s) ((s)->work && ((s)->st == MAIL_S_READY || (s)->st == MAIL_S_BUSY) ? (s)->work : NULL)

static void on_number(void *ctx, uint32_t n, const char *what) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->number)
        s->work->number(s->work_ctx, n, what);
}

static void on_list(void *ctx, unsigned attrs, char delim, const char *name, size_t len, bool cut) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->list)
        s->work->list(s->work_ctx, attrs, delim, name, len, cut);
}

static void on_search(void *ctx, uint32_t n) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->search)
        s->work->search(s->work_ctx, n);
}

static void on_status_item(void *ctx, const char *mailbox, const char *item, uint64_t value) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->status_item)
        s->work->status_item(s->work_ctx, mailbox, item, value);
}

static void on_error(void *ctx, const char *what) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->error)
        s->work->error(s->work_ctx, what);
}

static void on_fetch(void *ctx, const imap_fetch_t *f) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->fetch)
        s->work->fetch(s->work_ctx, f);
}

static void on_part(void *ctx, uint32_t seq, const imap_part_t *part) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->part)
        s->work->part(s->work_ctx, seq, part);
}

static void on_body(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                    bool done) {
    mail_session_t *s = ctx;
    if (WORK(s) && s->work->body)
        s->work->body(s->work_ctx, seq, section, data, n, done);
}

static const imap_handler_t handler = {
    .status = on_status,
    .cont = on_cont,
    .capability = on_capability,
    .number = on_number,
    .list = on_list,
    .search = on_search,
    .status_item = on_status_item,
    .error = on_error,
    .fetch = on_fetch,
    .part = on_part,
    .body = on_body,
};

// --- sending -------------------------------------------------------------------------------------

// Queue a command with no arguments, or with one raw argument (ours: printable ASCII).
// A server that answers before what we sent has all gone out (the transport took only part of
// it): the stream would be garbled, and part of the credentials could be left in the buffer.
// How far the output may go now: up to the next synchronizing literal's wait, else all of it.
static size_t out_limit(const mail_session_t *s) {
    return s->wait_idx < s->waits ? s->wait_at[s->wait_idx] : s->out_len;
}

static bool output_pending(mail_session_t *s) {
    if (s->out_pos >= out_limit(s) && !s->login_due)
        return false;
    fail(s, "the server answered before the command had been sent", NULL);
    return true;
}

// The output buffer is free for a new command (nothing queued, held or not).
static bool out_free(mail_session_t *s) {
    if (!s->out_len)
        return true;
    fail(s, "a command was queued over one not yet sent", NULL);
    return false;
}

static void out_clear(mail_session_t *s) {
    wipe(s->out, sizeof(s->out));
    s->out_len = s->out_pos = 0;
    s->waits = s->wait_idx = 0;
}

static bool send_cmd(mail_session_t *s, const char *name, const char *arg) {
    if (output_pending(s) || !out_free(s))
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
    memcpy(s->tag, tag, strlen(tag) + 1);   // the tag, not the stack bytes past it (#553)
    s->done = false;
    s->cont = false;
    return true;
}

static void queue_line(mail_session_t *s, const char *line, size_t n) {
    if (output_pending(s) || !out_free(s))
        return;
    memcpy(s->out, line, n);
    memcpy(s->out + n, "\r\n", 2);
    s->out_len = n + 2;
    s->out_pos = 0;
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
    if ((s->caps & MAIL_CAP_SASL_IR) && s->login) {
        if (!send_cmd(s, "AUTHENTICATE", "PLAIN"))
            return;
        s->out[s->out_len - 2] = ' ';       // for the line's end: login() goes on with it
        s->out_len--;
        s->sasl_sent = s->login_due = true;
    } else if (s->caps & MAIL_CAP_SASL_IR) {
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
static void flush_out(mail_session_t *s) {
    size_t limit = out_limit(s);
    while (s->out_pos < limit) {
        int w = s->io.write(s->io.ctx, s->out + s->out_pos, limit - s->out_pos);
        if (w < 0) {
            fail(s, "the connection failed while sending", NULL);
            return;
        }
        if (w == 0)
            return;
        s->out_pos += (size_t)w > limit - s->out_pos ? limit - s->out_pos : (size_t)w;
    }
    if (s->out_len && s->out_pos == s->out_len)
        out_clear(s);
}

static void flush(mail_session_t *s) {
    flush_out(s);
    if (!s->login_due || s->out_len || s->st != MAIL_S_AUTH)
        return;
    int r = s->login(s->io.ctx);
    if (r < 0)
        fail(s, "the login couldn't be sent", NULL);
    if (r <= 0)
        return;
    s->login_due = false;
    queue_line(s, "", 0);
    flush_out(s);
}

bool mail_session_sending(const mail_session_t *s) {
    return s->login_due || s->out_pos < out_limit(s) || s->lit == LIT_STREAM || s->lit == LIT_TAIL;
}

// --- the state machine ---------------------------------------------------------------------------

static void start(mail_session_t *s, const mail_io_t *io, uint32_t now_ms) {
    memset(s, 0, sizeof(*s));
    imap_init(&s->p, &handler, s);
    s->io = *io;
    s->st = MAIL_S_GREETING;
    s->last_ms = s->start_ms = now_ms;
    progress_restart(&s->floor, now_ms);
}

void mail_session_start_login(mail_session_t *s, const mail_io_t *io, int (*login)(void *ctx), uint32_t now_ms) {
    start(s, io, now_ms);
    s->login = login;
}

bool mail_session_start(mail_session_t *s, const mail_io_t *io, const char *user,
                        const char *password, size_t n, uint32_t now_ms) {
    start(s, io, now_ms);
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
    s->sasl_len = mime_b64_encode(plain, 2 + u + n, s->sasl, sizeof(s->sasl));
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
            if (s->login)
                s->login_due = true;
            else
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
    case MAIL_S_BUSY:
        // A "+" for the streamed literal only once the command's own literals (an 8-bit
        // folder name's) have all been taken and the line has gone out whole.
        if (s->lit == LIT_WAIT && s->cont && !s->done && s->wait_idx >= s->waits &&
            s->out_len == 0) {
            s->cont = false;
            s->lit = LIT_STREAM;        // the server takes the literal: it goes out from here
            return;
        }
        if (s->lit == LIT_STREAM && (s->done || s->cont)) {
            fail(s, "the server answered in the middle of the literal", s->text);
            return;
        }
        if (s->cont && !s->done) {
            s->cont = false;
            if (s->wait_idx < s->waits && s->out_pos == s->wait_at[s->wait_idx])
                s->wait_idx++;          // the server takes the literal: send on
            else
                fail(s, "the server asked for more than the command has", NULL);
            return;
        }
        if (s->done) {
            out_clear(s);               // refused before a literal went: the rest isn't sent
            s->done = false;
            s->lit = LIT_NONE;
            s->st = MAIL_S_READY;
        }
        return;
    case MAIL_S_DONE:
    case MAIL_S_FAILED:
        return;
    }
}

static void literal_pump(mail_session_t *s, uint32_t now_ms);

mail_state_t mail_session_step(mail_session_t *s, uint32_t now_ms) {
    if (s->st == MAIL_S_DONE || s->st == MAIL_S_FAILED)
        return s->st;
    flush(s);
    literal_pump(s, now_ms);
    // What a hold left unparsed goes first; nothing new is read while it lasts or bytes wait.
    if (!s->p.hold && s->rest_pos < s->rest_len) {
        size_t used = imap_feed_some(&s->p, s->rest + s->rest_pos, s->rest_len - s->rest_pos);
        s->rest_pos += used;
        if (imap_failed(&s->p))
            fail(s, "the server's answer can't be read", imap_why(&s->p));
        else
            after_events(s);
        flush(s);
        if (s->rest_pos >= s->rest_len) {
            wipe(s->rest, sizeof(s->rest));
            s->rest_len = s->rest_pos = 0;
        }
    }
    if (s->p.hold || s->rest_len) {
        s->last_ms = now_ms;                // our pause, not the server's silence
        progress_restart(&s->floor, now_ms);
        return s->st;
    }
    uint8_t buf[sizeof(s->rest)];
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
        progress_add(&s->floor, (size_t)r);
        got += (size_t)r;
        size_t used = imap_feed_some(&s->p, buf, (size_t)r);
        if (imap_failed(&s->p)) {
            fail(s, "the server's answer can't be read", imap_why(&s->p));
            break;
        }
        after_events(s);
        flush(s);
        if (s->p.hold) {                    // the rest waits for the release
            memcpy(s->rest, buf + used, (size_t)r - used);
            s->rest_len = (size_t)r - used;
            s->rest_pos = 0;
            s->last_ms = now_ms;
            progress_restart(&s->floor, now_ms);
            break;
        }
    }
    wipe(buf, sizeof(buf));
    literal_pump(s, now_ms);                // a "+" read in this step: the literal starts now
    bool waiting = s->st != MAIL_S_FAILED && s->st != MAIL_S_DONE && s->st != MAIL_S_READY;
    if (waiting && (uint32_t)(now_ms - s->last_ms) > MAIL_SESSION_TIMEOUT_MS)
        fail(s, "no answer from the server", "timed out");
    // A server that drips a byte at a time never goes silent: the login has a deadline of its own.
    else if (waiting && !s->logged_in && (uint32_t)(now_ms - s->start_ms) > MAIL_SESSION_LOGIN_MS)
        fail(s, "the login took too long", "timed out");
    // ...and after it, an answer that trickles in too slowly to be one (#532, audit F138).
    else if (waiting && s->logged_in &&
             !progress_ok(&s->floor, now_ms, MAIL_SESSION_FLOOR_MS, MAIL_SESSION_FLOOR_BYTES))
        fail(s, "the server's answer came too slowly", "under 1 KB in 2 minutes");
    else if (s->st == MAIL_S_BUSY && (uint32_t)(now_ms - s->cmd_ms) > MAIL_SESSION_CMD_MS)
        fail(s, "the server took too long over a command", "timed out");
    else if (s->st == MAIL_S_LOGOUT && (uint32_t)(now_ms - s->cmd_ms) > MAIL_SESSION_LOGOUT_MS)
        fail(s, "the logout took too long", "timed out");
    else if (!waiting)
        progress_restart(&s->floor, now_ms);    // between commands: nothing is awaited
    return s->st;
}

void mail_session_hold(mail_session_t *s) {
    imap_hold(&s->p);
}

void mail_session_release(mail_session_t *s) {
    s->p.hold = false;
}

bool mail_session_held(const mail_session_t *s) {
    return s->p.hold;
}

void mail_session_abort(mail_session_t *s, const char *why) {
    s->p.hold = false;
    if (s->st == MAIL_S_FAILED || s->st == MAIL_S_DONE)
        return;
    s->st = MAIL_S_DONE;
    snprintf(s->text, sizeof(s->text), "%s", why);
    s->tag[0] = '\0';
    s->login_due = false;
    wipe(s->sasl, sizeof(s->sasl));
    wipe(s->out, sizeof(s->out));
    s->out_len = s->out_pos = 0;
    wipe(s->rest, sizeof(s->rest));
    s->rest_len = s->rest_pos = 0;
}

void mail_session_logout(mail_session_t *s, uint32_t now_ms) {
    if (s->st != MAIL_S_READY)
        return;
    s->last_ms = s->cmd_ms = now_ms;
    progress_restart(&s->floor, now_ms);
    if (send_cmd(s, "LOGOUT", NULL))
        s->st = MAIL_S_LOGOUT;
}

void mail_session_handler(mail_session_t *s, const imap_handler_t *h, void *ctx) {
    s->work = h;
    s->work_ctx = ctx;
}

imap_cmd_t *mail_session_command(mail_session_t *s, const char *name) {
    if (s->st != MAIL_S_READY || s->out_len)
        return NULL;
    snprintf(s->next_tag, sizeof(s->next_tag), "a%u", ++s->tagn);
    imap_cmd_start(&s->cmd, (char *)s->out, sizeof(s->out),
                   (s->caps & MAIL_CAP_LITERALPLUS) != 0, s->next_tag, name);
    return &s->cmd;
}

bool mail_session_send(mail_session_t *s, uint32_t now_ms) {
    if (s->st != MAIL_S_READY || !s->next_tag[0])
        return false;
    size_t n = imap_cmd_end(&s->cmd);
    if (n == 0) {
        fail(s, "a command couldn't be built (too long, or an argument that can't be sent)",
             NULL);
        return false;
    }
    s->out_len = n;
    s->out_pos = 0;
    s->waits = s->cmd.waits;
    s->wait_idx = 0;
    memcpy(s->wait_at, s->cmd.wait_at, sizeof(s->wait_at));
    memcpy(s->tag, s->next_tag, sizeof(s->tag));
    s->next_tag[0] = '\0';
    s->done = s->cont = false;
    s->last_ms = s->cmd_ms = now_ms;
    progress_restart(&s->floor, now_ms);
    s->st = MAIL_S_BUSY;
    flush(s);
    return s->st != MAIL_S_FAILED;
}

bool mail_session_append(mail_session_t *s, const char *folder, size_t folder_len,
                         const char *flags, uint32_t n, const mail_source_t *src, uint32_t now_ms) {
    if (n == 0 || !src || !src->read || !src->check)
        return false;
    imap_cmd_t *c = mail_session_command(s, "APPEND");
    if (!c)
        return false;
    bool plus = (s->caps & MAIL_CAP_LITERALPLUS) != 0;
    char lit[16];
    snprintf(lit, sizeof(lit), plus ? "{%lu+}" : "{%lu}", (unsigned long)n);
    imap_cmd_string(c, folder, folder_len);
    if (flags)
        imap_cmd_raw(c, flags);
    imap_cmd_raw(c, lit);
    if (c->bad) {
        s->next_tag[0] = '\0';           // nothing sent: still READY
        s->out_len = 0;
        return false;
    }
    s->lit_src = *src;
    s->lit_left = n;
    s->lit = plus ? LIT_STREAM : LIT_WAIT;
    return mail_session_send(s, now_ms);
}

// The literal's next piece (all but its last byte), or at its end the source's check and then the
// last byte with the command's CRLF. A few pieces per step.
static void literal_pump(mail_session_t *s, uint32_t now_ms) {
    for (int k = 0; k < 4 && s->lit == LIT_STREAM && !s->out_len && s->st == MAIL_S_BUSY; k++) {
        if (s->lit_left) {
            size_t want = s->lit_left < 512 ? s->lit_left : 512;
            int got = s->lit_src.read(s->lit_src.ctx, s->out, want);
            if (got <= 0 || (size_t)got > want) {
                fail(s, "the literal can't be read", got == 0 ? "it ended short" : NULL);
                return;
            }
            s->lit_left -= (uint32_t)got;
            size_t send = (size_t)got;
            if (s->lit_left == 0) {
                s->lit_last = s->out[--send];   // held back until the check
            }
            s->out_len = send;
            s->out_pos = 0;
        } else {
            uint8_t extra;
            int more = s->lit_src.read(s->lit_src.ctx, &extra, 1);
            const char *why = more > 0 ? "the source holds more than the literal's size"
                            : more < 0 ? "the source can't be read to its end"
                                       : s->lit_src.check(s->lit_src.ctx);
            if (why) {
                fail(s, "the literal wasn't finished", why);    // one byte short: never completes
                return;
            }
            s->out[0] = s->lit_last;
            s->out[1] = '\r';
            s->out[2] = '\n';
            s->out_len = 3;
            s->out_pos = 0;
            s->lit = LIT_TAIL;
        }
        if (s->out_len == 0) {
            continue;                       // a one-byte read held back whole
        }
        flush(s);
        s->last_ms = s->cmd_ms = now_ms;    // the literal moving isn't the server's silence
        progress_restart(&s->floor, now_ms);
    }
}

imap_status_t mail_session_result(const mail_session_t *s) {
    return s->done_st;
}

const char *mail_session_text(const mail_session_t *s) {
    return s->text;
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
