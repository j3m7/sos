// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fake_tls.h.

#include "fake_tls.h"

#include "core/keyprov.h"

#include <stdio.h>
#include <string.h>

tls_conn_t fake_tls[3];
unsigned fake_tls_opened, fake_tls_closed;
bool fake_tls_none;
tls_use_t fake_tls_use;

void fake_tls_reset(void) {
    memset(fake_tls, 0, sizeof fake_tls);
    fake_tls_opened = fake_tls_closed = 0;
    fake_tls_none = false;
}

void fake_tls_gives(tls_conn_t *c, const char *s) {
    size_t n = strlen(s);
    memcpy(c->in + c->in_len, s, n);
    c->in_len += n;
}

void fake_tls_fails(tls_conn_t *c, const char *why) {
    c->state = TLS_FAILED;
    c->error = why;
}

static tls_conn_t *opens(const char *host, uint16_t port, uint32_t ms, bool plain, bool clear_first) {
    for (int i = 0; i < 3 && !fake_tls_none; i++) {
        tls_conn_t *c = &fake_tls[i];
        if (c->open)
            continue;
        *c = (tls_conn_t){ .open = true, .plain = plain, .clear_first = clear_first, .port = port, .timeout_ms = ms,
                           .then = TLS_READY, .room = sizeof c->sent, .error = "" };
        snprintf(c->host, sizeof c->host, "%s", host);
        fake_tls_opened++;
        return c;
    }
    return NULL;
}

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o, uint32_t ms, tls_use_t use) {
    return (fake_tls_use = use) != TLS_SYSTEM ? opens(host, port, ms, false, o && o->clear_first) : NULL;
}

tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o, uint32_t ms, tls_use_t use) {
    (void)o;
    return (fake_tls_use = use) != TLS_SYSTEM ? opens(host, port, ms, true, false) : NULL;
}

bool tls_is_plain(const tls_conn_t *c) { return c->plain; }
tls_state_t tls_state(const tls_conn_t *c) { return c->state; }
tls_state_t tls_poll(tls_conn_t *c) {
    if (++c->steps == c->opens_in)
        c->state = TLS_READY;
    return c->state;
}
const char *tls_error(const tls_conn_t *c) { return c->error; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { return &c->stats; }

static int gives(tls_conn_t *c, void *buf, size_t len) {
    size_t n = c->in_len - c->in_at;
    if (!n) {
        if (c->then == TLS_READY)
            return 0;
        c->state = c->then;
        if (c->then == TLS_FAILED)
            c->error = "cut short";
        return -1;
    }
    if (n > len)
        n = len;
    memcpy(buf, c->in + c->in_at, n);
    c->in_at += n;
    return (int)n;
}

static int takes(tls_conn_t *c, const void *buf, size_t len) {
    if (c->gone) {
        fake_tls_fails(c, "reset");
        return -1;
    }
    if (c->again_len && (c->again_len != len || memcmp(c->again, buf, len)))
        c->broken++;
    c->again_len = 0;
    if (!c->room) {
        c->again_len = len < sizeof c->again ? len : sizeof c->again;
        memcpy(c->again, buf, c->again_len);
        return 0;
    }
    size_t n = len < c->room ? len : c->room;
    memcpy(c->sent + c->sent_len, buf, n);
    c->sent_len += n;
    c->room -= n;
    return (int)n;
}

int tls_read(tls_conn_t *c, void *buf, size_t len) { return c->state == TLS_READY ? gives(c, buf, len) : -1; }
int tls_write(tls_conn_t *c, const void *buf, size_t len) { return c->state == TLS_READY ? takes(c, buf, len) : -1; }
int tls_clear_read(tls_conn_t *c, void *buf, size_t len) { return c->state == TLS_CLEAR ? gives(c, buf, len) : -1; }
int tls_clear_write(tls_conn_t *c, const void *buf, size_t len) {
    return c->state == TLS_CLEAR ? takes(c, buf, len) : -1;
}

void tls_clear_fail(tls_conn_t *c, const char *why) { fake_tls_fails(c, why); }

bool tls_start_tls(tls_conn_t *c) {
    if (c->in_at < c->in_len) {
        fake_tls_fails(c, "sent too much");
        return false;
    }
    c->state = TLS_HANDSHAKE;
    return true;
}

void tls_close(tls_conn_t *c) {
    c->open = false;
    fake_tls_closed++;
}

size_t fake_wiped;
void keyprov_wipe(void *p, size_t len) {
    memset(p, 0, len);
    fake_wiped += len;
}
