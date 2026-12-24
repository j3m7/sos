// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SMTP connection up to the login (see smtp_conn.h).

#include "mail/smtp_conn.h"

#include "core/heaptag.h"
#include "mail/mail_net.h"

tls_conn_t *smtp_conn_open(const mail_account_t *a, uint32_t timeout_ms) {
    if (!a->smtp_starttls)
        return tls_open(a->smtp, a->smtp_port, NULL, timeout_ms, TLS_USER);
    tls_opts_t o = {.clear_first = true};
    return tls_open_ex(a->smtp, a->smtp_port, &o, timeout_ms, TLS_USER);
}

static int clear_read(void *ctx, uint8_t *buf, size_t cap) {
    int r = tls_clear_read(ctx, buf, cap);
    if (r > 0)
        mail_net_moved();
    return r;
}

static int clear_write(void *ctx, const uint8_t *buf, size_t n) {
    int w = tls_clear_write(ctx, buf, n);
    if (w > 0)
        mail_net_moved();
    return w;
}

void smtp_conn_drop(starttls_t **clear) {
    heap_release(HEAP_MAIL, *clear);
    *clear = NULL;
}

tls_state_t smtp_conn_poll(tls_conn_t *c, starttls_t **clear) {
    tls_state_t st = tls_poll(c);
    if (st == TLS_CLEAR) {
        if (!*clear) {
            *clear = heap_zalloc(HEAP_MAIL, sizeof(**clear));
            if (!*clear) {
                tls_clear_fail(c, "out of memory");
                return tls_poll(c);
            }
            mail_io_t io = {clear_read, clear_write, c};
            starttls_start(*clear, &io);
        }
        starttls_state_t s = starttls_step(*clear);
        if (s != STARTTLS_GO && s != STARTTLS_FAILED)
            return tls_poll(c);
        if (s == STARTTLS_FAILED)
            tls_clear_fail(c, starttls_error(*clear));  // unless the connection failed first
        smtp_conn_drop(clear);                  // before the handshake, which needs the room
        if (s == STARTTLS_GO)
            // The hello goes out now, the rest on the next step. Refused: the connection says why.
            return tls_start_tls(c) ? TLS_HANDSHAKE : tls_poll(c);
        return tls_poll(c);
    }
    if (*clear)
        smtp_conn_drop(clear);                  // it failed or timed out in the clear
    return st;
}

bool smtp_conn_login(const mail_account_t *a, smtp_t *s, const mail_io_t *io, const char *password,
                     size_t len, const char *domain, uint32_t now_ms) {
    return (a->smtp_starttls ? smtp_start_greeted : smtp_start)(s, io, a->user, password, len,
                                                                domain, now_ms);
}
