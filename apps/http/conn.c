// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// http as a program: what src/net/http.c asks of tls/tls.h, by a program's calls on connections (net/progconn_abi.h). DNS, TCP, TLS
// and the check of the certificate are SOS's. One connection at a time, as http has one.

#include <stdio.h>
#include <string.h>

#include "apps/http/conn.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "tls/tls.h"

struct tls_conn {
    int handle;                         // below 0: there is none, and `state` says so
    tls_state_t state;
    bool full;                          // the last write wasn't taken
    sos_conn_info_t info;
    tls_stats_t stats;
    uint8_t ahead[SOS_IO_MAX];          // http.c takes 1 KB at a time: each a call, if it weren't for this
    size_t at, len;
};
static struct tls_conn one;

#if defined __arm__ && !defined PKG     // pkg has tar's (apps/tar/card.c)
int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    register uintptr_t r0 __asm__("r0") = a;
    register uintptr_t r1 __asm__("r1") = b;
    register uintptr_t r2 __asm__("r2") = c;
    register uintptr_t r3 __asm__("r3") = d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return (int)r0;
}
#endif

static void fails(tls_conn_t *c, const char *why) {
    c->state = TLS_FAILED;
    if (!c->info.error[0])
        snprintf(c->info.error, sizeof c->info.error, "%s", why);
}

// How it stands, and what is known of it. An older firmware gives less: the rest is zero.
static void ask(tls_conn_t *c) {
    sos_conn_info_t *i = &c->info;
    memset(i, 0, sizeof *i);
    if (sos(SOS_CALL_CONN_INFO, (uintptr_t)c->handle, (uintptr_t)i, sizeof *i, 0) < 0) {
        fails(c, "the connection is gone");
        return;
    }
    tls_stats_t *s = &c->stats;
    s->tls12 = i->flags & SOS_CONN_IS_TLS12;
    s->cert_known = i->flags & SOS_CONN_CERT_KNOWN;
    s->untrusted = i->flags & SOS_CONN_UNTRUSTED;
    s->handshake_us = (uint64_t)i->handshake_ms * 1000;
    s->cert_not_after = i->cert_not_after;
    snprintf(s->cert_subject, sizeof s->cert_subject, "%s", i->subject);
    snprintf(s->cert_issuer, sizeof s->cert_issuer, "%s", i->issuer);
    snprintf(s->untrusted_issuer, sizeof s->untrusted_issuer, "%s", i->untrusted_issuer);
}

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms, tls_use_t use) {
    (void)o, (void)use;                 // http asks for nothing special, and SOS knows who it runs as
    tls_conn_t *c = &one;
    memset(c, 0, sizeof *c);
    sos_connect_t to = { .bytes = sizeof to, .port = port, .flags = SOS_CONN_TLS, .timeout_ms = timeout_ms };
    snprintf(to.host, sizeof to.host, "%s", host);
    c->handle = sos(SOS_CALL_CONNECT, (uintptr_t)&to, sizeof to, 0, 0);
    if (c->handle == -SOS_ENOMEM)
        return NULL;
    if (c->handle < 0)
        fails(c, c->handle == -SOS_ENOSYS ? "this firmware has no connections for programs" : "no connection");
    return c;
}

// http takes https alone.
tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms, tls_use_t use) {
    (void)host, (void)port, (void)o, (void)timeout_ms, (void)use;
    return NULL;
}
bool tls_is_plain(const tls_conn_t *c) { (void)c; return false; }

tls_state_t tls_poll(tls_conn_t *c) {
    if (c->state >= TLS_READY)          // from here on reading and writing tell
        return c->state;
    ask(c);
    switch (c->info.state) {
    case SOS_CONN_READY: c->state = TLS_READY; break;
    case SOS_CONN_ENDED: c->state = TLS_READY; break;       // writing or reading says that it has
    case SOS_CONN_FAILED: fails(c, "no reason given"); break;
    default: break;
    }
    return c->state;
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->at == c->len) {
        if (c->state != TLS_READY)
            return -1;
        int n = sos(SOS_CALL_READ, (uintptr_t)c->handle, (uintptr_t)c->ahead, sizeof c->ahead, 0);
        if (n == -SOS_EAGAIN)
            return 0;
        if (n == 0)
            c->state = TLS_CLOSED;
        if (n < 0) {
            ask(c);
            fails(c, "no reason given");
        }
        if (n <= 0)
            return -1;
        c->at = 0;
        c->len = (size_t)n;
    }
    size_t n = c->len - c->at < len ? c->len - c->at : len;
    memcpy(buf, c->ahead + c->at, n);
    c->at += n;
    return (int)n;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    int n = sos(SOS_CALL_WRITE, (uintptr_t)c->handle, (uintptr_t)buf, len < SOS_IO_MAX ? len : SOS_IO_MAX, 0);
    c->full = n == -SOS_EAGAIN;
    if (n >= 0 || c->full)
        return n < 0 ? 0 : n;
    ask(c);
    fails(c, "the server ended the connection");
    return -1;
}

const char *tls_error(const tls_conn_t *c) { return c->info.error; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { return &c->stats; }

void tls_close(tls_conn_t *c) {
    if (c && c->handle >= 0)
        sos(SOS_CALL_CLOSE, (uintptr_t)c->handle, 0, 0, 0);
}

void conn_wait(uint32_t ms) {
    bool opening = one.state < TLS_READY;
    sos_poll_t on = { one.handle, opening || one.full ? SOS_POLL_WRITE : SOS_POLL_READ, 0 };
    if (sos(SOS_CALL_POLL, (uintptr_t)&on, 1, ms, 0) < 0)
        sos(SOS_CALL_SLEEP, 200000, 0, 0, 0);       // never a loop without a pause: http's own times end it
}
