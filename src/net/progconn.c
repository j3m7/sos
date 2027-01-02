// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See progconn.h.

#include "net/progconn.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "native/abi.h"
#include "script/script_codec.h"

static progconn_one_t *one_of(progconn_t *p, uint32_t handle) {
    uint32_t i = handle - SOS_CONN_FIRST;       // a number below it becomes a huge one
    return i < SOS_CONN_MAX && p->one[i].c ? &p->one[i] : NULL;
}

bool progconn_takes(const openfiles_req_t *req) {
    switch (req->number) {
    case SOS_CALL_CONNECT:
    case SOS_CALL_START_TLS:
    case SOS_CALL_CONN_INFO:
    case SOS_CALL_POLL:
    case SOS_CALL_SECRET_SEND:
        return true;
    case SOS_CALL_READ:
    case SOS_CALL_WRITE:
    case SOS_CALL_CLOSE:
        return req->arg[0] - SOS_CONN_FIRST < SOS_CONN_MAX;
    default:
        return false;
    }
}

static bool carries(tls_state_t s) {            // the program's bytes
    return s == TLS_READY || s == TLS_CLEAR;
}

static int get(tls_conn_t *c, void *to, size_t n) {
    return tls_state(c) == TLS_CLEAR ? tls_clear_read(c, to, n) : tls_read(c, to, n);
}

static void look_ahead(progconn_one_t *o) {
    if (o->ahead_len || !carries(tls_state(o->c)))
        return;
    int n = get(o->c, o->ahead, sizeof o->ahead);
    o->ahead_len = n > 0 ? (uint32_t)n : 0;
}

// Text and secret, and behind them the same encoded.
#define LINE_RAW (SOS_SECRET_TEXT + PROGCONN_SECRET)
#define LINE_MAX_BYTES (LINE_RAW + LINE_RAW / 3 * 4 + 8)

static void out_done(progconn_one_t *o) {
    o->out_at = o->out_len = 0;
    if (o->line)
        keyprov_wipe(o->line, LINE_MAX_BYTES);
    heap_release(HEAP_NATIVE, o->line);
    o->line = NULL;
}

static void push_out(progconn_one_t *o) {
    // First what the server said last: a write to one that has gone fails the connection, and with it goes
    // what came before.
    if (o->out_len)
        look_ahead(o);
    while (o->out_at < o->out_len) {
        tls_state_t s = tls_state(o->c);
        if (!carries(s)) {
            if (s == TLS_CLOSED || s == TLS_FAILED)
                out_done(o);                    // it will never go
            return;
        }
        const uint8_t *from = (o->line ? o->line : o->out) + o->out_at;
        size_t n = o->out_len - o->out_at;
        int put = s == TLS_CLEAR ? tls_clear_write(o->c, from, n) : tls_write(o->c, from, n);
        if (put > 0)
            o->out_at += (uint32_t)put;
        else if (!put)
            return;
    }
    out_done(o);
}

static void one_close(progconn_one_t *o) {
    tls_close(o->c);
    out_done(o);
    memset(o, 0, sizeof *o);
}

void progconn_tick(progconn_t *p) {
    for (int i = 0; i < SOS_CONN_MAX; i++)
        if (p->one[i].c) {
            tls_poll(p->one[i].c);          // the only place: each may be a costly step of a handshake
            push_out(&p->one[i]);
        }
}

void progconn_end(progconn_t *p) {
    for (int i = 0; i < SOS_CONN_MAX; i++)
        if (p->one[i].c)
            one_close(&p->one[i]);
    p->waiting = false;
}

// --- the calls ---------------------------------------------------------------------------------------

static int32_t do_connect(progconn_t *p, const uint8_t *data, uint32_t len) {
    sos_connect_t a;
    if (len < sizeof a || len > SOS_IO_MAX)
        return -SOS_EINVAL;
    memcpy(&a, data, sizeof a);
    if (a.bytes != len)
        return -SOS_EINVAL;
    for (uint32_t i = sizeof a; i < len; i++)   // something this firmware doesn't know is asked for
        if (data[i])
            return -SOS_EINVAL;
    size_t n = strnlen(a.host, sizeof a.host);
    if (!n || n == sizeof a.host || !a.port || !a.timeout_ms || a.timeout_ms > SOS_CONN_TIMEOUT_MAX ||
        a.flags < SOS_CONN_TLS || a.flags > SOS_CONN_PLAIN)
        return -SOS_EINVAL;
    for (size_t i = 0; i < n; i++)              // it is shown in errors
        if (a.host[i] <= ' ' || a.host[i] >= 0x7f)
            return -SOS_EINVAL;
    int i = 0;
    while (i < SOS_CONN_MAX && p->one[i].c)
        i++;
    if (i == SOS_CONN_MAX)
        return -SOS_EMFILE;
    const tls_use_t use = p->root ? TLS_ROOT : TLS_USER;
    tls_opts_t o = { .clear_first = a.flags == SOS_CONN_CLEAR_FIRST };
    progconn_one_t *one = &p->one[i];
    memset(one, 0, sizeof *one);
    one->c = a.flags == SOS_CONN_PLAIN ? tls_open_plain(a.host, a.port, NULL, a.timeout_ms, use)
                                       : tls_open_ex(a.host, a.port, &o, a.timeout_ms, use);
    memcpy(one->host, a.host, sizeof one->host);
    one->port = a.port;
    return one->c ? SOS_CONN_FIRST + i : -SOS_ENOMEM;
}

static int32_t do_start_tls(progconn_one_t *o) {
    if (tls_state(o->c) != TLS_CLEAR)
        return -SOS_EINVAL;
    push_out(o);
    if (o->out_len)
        return tls_state(o->c) == TLS_CLEAR ? -SOS_EAGAIN : -SOS_EIO;
    if (o->ahead_len) {                         // tls_start_tls() can't see these
        tls_clear_fail(o->c, "the server sent more than its answer before TLS began");
        return -SOS_EIO;
    }
    return tls_start_tls(o->c) ? 0 : -SOS_EIO;
}

static uint16_t state_of(tls_state_t s) {
    switch (s) {
    case TLS_RESOLVING:
    case TLS_CONNECTING: return SOS_CONN_OPENING;
    case TLS_CLEAR:      return SOS_CONN_CLEAR;
    case TLS_HANDSHAKE:  return SOS_CONN_HANDSHAKE;
    case TLS_READY:      return SOS_CONN_READY;
    case TLS_CLOSED:     return SOS_CONN_ENDED;
    case TLS_FAILED:     return SOS_CONN_FAILED;
    }
    return SOS_CONN_FAILED;
}

static int32_t do_info(progconn_one_t *o, uint32_t room, uint8_t *data, openfiles_ans_t *ans) {
    sos_conn_info_t i = { .state = state_of(tls_state(o->c)) };
    if (room < offsetof(sos_conn_info_t, error))
        return -SOS_EINVAL;
    const tls_stats_t *st = tls_is_plain(o->c) ? NULL : tls_stats(o->c);
    if (st) {
        i.flags = (uint16_t)((st->tls12 ? SOS_CONN_IS_TLS12 : 0) |
                             (st->dates_unchecked ? SOS_CONN_DATES_UNCHECKED : 0) |
                             (st->cert_known ? SOS_CONN_CERT_KNOWN : 0) |
                             (st->untrusted && !st->roots_unused ? SOS_CONN_UNTRUSTED : 0));
        snprintf(i.subject, sizeof i.subject, "%s", st->cert_subject);
        snprintf(i.issuer, sizeof i.issuer, "%s", st->cert_issuer);
        i.cert_not_after = st->cert_not_after;
        i.handshake_ms = (uint32_t)(st->handshake_us / 1000);
        snprintf(i.untrusted_issuer, sizeof i.untrusted_issuer, "%s", st->untrusted_issuer);
    }
    snprintf(i.error, sizeof i.error, "%s", tls_error(o->c));
    i.bytes = room < sizeof i ? room : (uint32_t)sizeof i;
    memcpy(data, &i, i.bytes);
    if ((i.bytes > offsetof(sos_conn_info_t, error) && i.bytes <= offsetof(sos_conn_info_t, cert_not_after)) ||
        i.bytes > offsetof(sos_conn_info_t, untrusted_issuer))
        data[i.bytes - 1] = 0;                  // a text cut by the room keeps its zero
    ans->len = i.bytes;
    return (int32_t)i.bytes;
}

static int32_t do_read(progconn_one_t *o, uint32_t want, uint8_t *data, openfiles_ans_t *ans) {
    if (want > SOS_IO_MAX)
        want = SOS_IO_MAX;
    if (!want)
        return 0;
    uint32_t n = o->ahead_len - o->ahead_at;
    if (n) {                                    // alone: what follows may be an error, which the next read says
        if (n > want)
            n = want;
        memcpy(data, o->ahead + o->ahead_at, n);
        o->ahead_at += n;
        if (o->ahead_at == o->ahead_len)
            o->ahead_at = o->ahead_len = 0;
        ans->len = n;
        return (int32_t)n;
    }
    if (carries(tls_state(o->c))) {
        int got = get(o->c, data, want);
        if (got > 0) {
            ans->len = (uint32_t)got;
            return got;
        }
    }
    switch (tls_state(o->c)) {
    case TLS_CLOSED: ans->end = true; return 0;
    case TLS_FAILED: return -SOS_EIO;
    default:         return -SOS_EAGAIN;
    }
}

static int32_t do_write(progconn_one_t *o, const uint8_t *data, uint32_t len) {
    if (len > SOS_IO_MAX)
        return -SOS_EINVAL;
    push_out(o);
    look_ahead(o);                              // the server's end is seen before the bytes are taken
    tls_state_t s = tls_state(o->c);
    if (s == TLS_CLOSED || s == TLS_FAILED)
        return -SOS_EIO;
    if (!carries(s) || o->out_len)
        return -SOS_EAGAIN;
    memcpy(o->out, data, len);
    o->out_len = len;
    push_out(o);
    return (int32_t)len;
}

// Before, the secret and after as the form has it. In o->line, so that the secret is in one place in SRAM and goes
// out as any write does.
static int32_t do_secret(progconn_t *p, const uint8_t *data, uint32_t len) {
    sos_secret_send_t a;
    if (len < sizeof a || len > SOS_IO_MAX)
        return -SOS_EINVAL;
    memcpy(&a, data, sizeof a);
    if (a.bytes != len)
        return -SOS_EINVAL;
    for (uint32_t i = sizeof a; i < len; i++)
        if (data[i])
            return -SOS_EINVAL;
    progconn_one_t *o = one_of(p, (uint32_t)a.handle);
    if (!o)
        return -SOS_EBADF;
    if ((a.form != SOS_SECRET_RAW && a.form != SOS_SECRET_BASE64) || !memchr(a.name, 0, sizeof a.name) ||
        (uint32_t)a.before + a.after > SOS_SECRET_TEXT)
        return -SOS_EINVAL;
    push_out(o);
    look_ahead(o);
    tls_state_t s = tls_state(o->c);
    if (tls_is_plain(o->c) || s == TLS_CLEAR)
        return -SOS_EACCES;
    if (s == TLS_CLOSED || s == TLS_FAILED)
        return -SOS_EIO;
    if (o->secret_sent)
        return -SOS_EBUSY;
    if (s != TLS_READY || o->out_len || tls_stats(o->c)->dates_unchecked)
        return -SOS_EAGAIN;
    uint8_t *line = heap_zalloc_in(HEAP_NATIVE, HEAP_INTERNAL, LINE_MAX_BYTES);
    if (!line)
        return -SOS_ENOMEM;
    memcpy(line, a.text, a.before);
    char *secret = (char *)line + a.before;
    int32_t err = p->secret ? p->secret(p->secret_of, a.name, o->host, o->port, secret) : -SOS_ENOENT;
    o->line = line;                             // out_done() wipes it from here on
    if (err) {
        out_done(o);
        return err;
    }
    size_t n = a.before + strnlen(secret, PROGCONN_SECRET);
    memcpy(line + n, a.text + a.before, a.after);
    n += a.after;
    if (a.form == SOS_SECRET_BASE64) {
        script_b64_encode(line, n, (char *)line + LINE_RAW, false);
        n = script_b64_encoded_len(n, false);
        memmove(line, line + LINE_RAW, n);
    }
    o->out_len = (uint32_t)n;
    o->secret_sent = true;
    push_out(o);
    return 0;
}

static uint16_t ready(progconn_one_t *o, uint16_t want) {
    uint16_t got = 0;
    if (want & SOS_POLL_READ) {
        look_ahead(o);
        tls_state_t s = tls_state(o->c);
        if (o->ahead_len || s == TLS_CLOSED || s == TLS_FAILED)
            got |= SOS_POLL_READ;
    }
    push_out(o);
    tls_state_t s = tls_state(o->c);
    if ((want & SOS_POLL_WRITE) && !o->out_len && (carries(s) || s == TLS_CLOSED || s == TLS_FAILED))
        got |= SOS_POLL_WRITE;                  // or it says -SOS_EIO
    return s == TLS_FAILED ? got | SOS_POLL_FAILED : got;
}

// False: none is ready yet.
static bool do_poll(progconn_t *p, uint32_t ms, uint8_t *data, uint32_t len, uint64_t now, openfiles_ans_t *ans,
                    uint64_t *due) {
    sos_poll_t l[SOS_POLL_MAX];
    uint32_t n = len / sizeof *l;
    ans->value = -SOS_EINVAL;
    bool waited = p->waiting;
    p->waiting = false;                         // a refusal ends the wait: its screen may have gone meanwhile
    if (!n || n > SOS_POLL_MAX || len % sizeof *l)
        return true;
    memcpy(l, data, len);
    for (uint32_t i = 0; i < n; i++) {          // all of them, before anything is read
        if (l[i].want & ~(SOS_POLL_READ | SOS_POLL_WRITE))
            return true;
        if (l[i].handle == SOS_POLL_KEYS) {
            if (l[i].want == SOS_POLL_READ && p->keys != PROGCONN_NO_SCREEN)
                continue;
            ans->value = l[i].want == SOS_POLL_READ ? -SOS_EBADF : -SOS_EINVAL;
            return true;
        }
        if (l[i].handle == SOS_POLL_INPUT && p->input != PROGCONN_NO_PIPE) {
            if (l[i].want == SOS_POLL_READ)
                continue;
            ans->value = -SOS_EINVAL;
            return true;
        }
        if (l[i].handle == SOS_POLL_LINE && p->line != PROGCONN_NO_LINE) {
            if (l[i].want == SOS_POLL_READ)
                continue;
            ans->value = -SOS_EINVAL;
            return true;
        }
        if (!one_of(p, (uint32_t)l[i].handle)) {
            ans->value = -SOS_EBADF;
            return true;
        }
    }
    int32_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (l[i].handle == SOS_POLL_KEYS)
            l[i].got = p->keys == PROGCONN_KEYS ? SOS_POLL_READ : 0;
        else if (l[i].handle == SOS_POLL_INPUT)
            l[i].got = p->input == PROGCONN_INPUT ? SOS_POLL_READ : 0;
        else if (l[i].handle == SOS_POLL_LINE)
            l[i].got = p->line == PROGCONN_LINE_OVER ? SOS_POLL_READ : 0;
        else
            l[i].got = ready(one_of(p, (uint32_t)l[i].handle), l[i].want);
        count += l[i].got != 0;
    }
    if (!waited)
        p->until = ms == SOS_POLL_FOREVER ? UINT64_MAX : now + (uint64_t)ms * 1000;
    if (!count && now < p->until) {
        *due = p->until;
        p->waiting = true;
        return false;
    }
    memcpy(data, l, len);
    ans->value = count;
    ans->len = len;
    return true;
}

// False: what was written last isn't out yet.
static bool do_close(progconn_one_t *o, uint64_t now, uint64_t *due) {
    push_out(o);
    if (o->out_len) {
        if (!o->close_by)
            o->close_by = now + PROGCONN_CLOSE_US;
        if (now < o->close_by) {
            *due = o->close_by;
            return false;
        }
    }
    one_close(o);
    return true;
}

bool progconn_serve(progconn_t *p, const openfiles_req_t *req, uint8_t *data, uint64_t now_us,
                    openfiles_ans_t *ans, uint64_t *due) {
    *ans = (openfiles_ans_t){ .err = FS_OK };
    *due = UINT64_MAX;
    if (req->number == SOS_CALL_CONNECT) {
        ans->value = do_connect(p, data, req->len);
        return true;
    }
    if (req->number == SOS_CALL_SECRET_SEND) {
        ans->value = do_secret(p, data, req->len);
        return true;
    }
    if (req->number == SOS_CALL_POLL)
        return do_poll(p, req->arg[0], data, req->len, now_us, ans, due);
    progconn_one_t *o = one_of(p, req->arg[0]);
    if (!o) {
        ans->value = -SOS_EBADF;
        return true;
    }
    switch (req->number) {
    case SOS_CALL_START_TLS: ans->value = do_start_tls(o); return true;
    case SOS_CALL_CONN_INFO: ans->value = do_info(o, req->arg[1], data, ans); return true;
    case SOS_CALL_READ:      ans->value = do_read(o, req->arg[1], data, ans); return true;
    case SOS_CALL_WRITE:     ans->value = do_write(o, data, req->len); return true;
    case SOS_CALL_CLOSE:     return do_close(o, now_us, due);
    default:                 ans->value = -SOS_ENOSYS; return true;
    }
}
