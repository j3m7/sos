// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See conn.h.

#include "conn.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "files/openfiles_abi.h"
#include "proto/starttls.h"
#include "native/abi.h"
#include "net/progconn_abi.h"

#define CONNECT_MS 30000
#define WAIT_MS    1000                 // the session's own times are looked at this often

char conn_why[256];
bool conn_stopped;
static int conn = -1;
static const account_ui_t *ui;

static int call(int number, int a, int b, int c) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}
static int ptr(const void *p) { return (int)(uintptr_t)p; }

uint32_t conn_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

uint64_t conn_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

bool conn_random(void *to, size_t n) { return call(SOS_CALL_RANDOM, ptr(to), (int)n, 0) == (int)n; }

void conn_begin(const account_ui_t *who) {
    ui = who;
    conn_why[0] = '\0';
    conn_stopped = false;
}

static bool failed(const char *why) {
    snprintf(conn_why, sizeof conn_why, "%s", why);
    return false;
}

// --- reading and writing -------------------------------------------------------------------------------

// The session takes 256 bytes at a time: each a question to core 0, if it weren't for this.
static uint8_t ahead[4096];
static size_t ahead_at, ahead_len;

static int io_read(void *ctx, uint8_t *to, size_t cap) {
    (void)ctx;
    if (ahead_at == ahead_len) {
        int n = call(SOS_CALL_READ, conn, ptr(ahead), sizeof ahead);
        if (n <= 0)
            return n == -SOS_EAGAIN ? 0 : -1;
        ahead_at = 0;
        ahead_len = (size_t)n;
    }
    size_t n = ahead_len - ahead_at < cap ? ahead_len - ahead_at : cap;
    memcpy(to, ahead + ahead_at, n);
    ahead_at += n;
    return (int)n;
}

static int io_write(void *ctx, const uint8_t *from, size_t n) {
    (void)ctx;
    int r = call(SOS_CALL_WRITE, conn, ptr(from), (int)n);
    return r == -SOS_EAGAIN ? 0 : r;
}

const mail_io_t conn_io = { io_read, io_write, NULL };

int conn_secret(const char *name, const char *user) {
    static sos_secret_send_t send;
    size_t n = user ? strlen(user) + 2 : 0;     // NUL, the name, NUL, and core 0 puts the password behind it
    send = (sos_secret_send_t){ .bytes = sizeof send, .handle = conn, .form = SOS_SECRET_BASE64, .before = (uint16_t)n };
    snprintf(send.name, sizeof send.name, "%s", name);
    if (n)
        memcpy(send.text + 1, user, n - 2);
    int r = call(SOS_CALL_SECRET_SEND, ptr(&send), sizeof send, 0);
    if (r == -SOS_EAGAIN)
        return 0;
    if (r < 0)
        snprintf(conn_why, sizeof conn_why, "the secret \"%s\": %s", name,
                 r == -SOS_ENOENT   ? "there is none of that name: secret add"
                 : r == -SOS_EACCES ? "it isn't for this server"
                 : r == -SOS_EIO    ? "it doesn't open any more, or the connection was lost"
                                    : "it can't be sent");
    return r < 0 ? -1 : 1;
}

// --- waiting -------------------------------------------------------------------------------------------

static void rest(void) {
    struct timespec t = { .tv_nsec = 200000000 };
    nanosleep(&t, NULL);
}

// For the connection, or a key.
static void wait_for(unsigned want) {
    sos_poll_t on[2] = { { .handle = conn, .want = (uint16_t)want }, { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ } };
    if (call(SOS_CALL_POLL, ptr(on), ui->keys ? 2 : 1, WAIT_MS) < 0)
        rest();         // never a loop without a pause; the session's times end it
    if (ui->wait && ui->wait(ui->arg, on[1].got))
        conn_stopped = true;
}

void conn_wait(bool sending) {
    if (ahead_at < ahead_len)           // the session stops after 2 KB: the rest is here, and core 0 knows of nothing
        return;
    wait_for(SOS_POLL_READ | (sending ? SOS_POLL_WRITE : 0));
}

static sos_conn_info_t info;

void conn_reason(void) {
    if (!conn_why[0] && call(SOS_CALL_CONN_INFO, conn, ptr(&info), sizeof info) > 0 && info.state == SOS_CONN_FAILED)
        failed(info.error);
}

// --- opening and closing ------------------------------------------------------------------------------

// The part before TLS: a step of it. False: it failed.
static bool in_the_clear(starttls_t *s) {
    starttls_state_t st = starttls_step(s);
    if (st == STARTTLS_FAILED) {
        conn_reason();
        return conn_why[0] ? false : failed(starttls_error(s));
    }
    if (st != STARTTLS_GO) {
        wait_for(SOS_POLL_READ | (s->out_pos < s->out_len ? SOS_POLL_WRITE : 0));
        return true;
    }
    // What core 0 has it refuses; what was read ahead here only we know of. Neither may pass for the server's words over TLS.
    if (ahead_at < ahead_len)
        return failed("the server sent more than its answer before TLS began");
    if (call(SOS_CALL_START_TLS, conn, 0, 0) >= 0)
        return true;
    conn_reason();
    return conn_why[0] ? false : failed("TLS can't be started");
}

bool conn_open(const char *host, uint16_t port, bool starttls) {
    static sos_connect_t to;
    static starttls_t clear;
    ahead_at = ahead_len = 0;
    to = (sos_connect_t){ .bytes = sizeof to, .port = port, .flags = starttls ? SOS_CONN_CLEAR_FIRST : SOS_CONN_TLS,
                          .timeout_ms = CONNECT_MS };
    snprintf(to.host, sizeof to.host, "%s", host);
    conn = call(SOS_CALL_CONNECT, ptr(&to), sizeof to, 0);
    if (conn < 0) {
        snprintf(conn_why, sizeof conn_why, conn == -SOS_ENOSYS ? "this firmware has no calls for connections" : "no connection (%d)",
                 conn);
        return false;
    }
    starttls_start(&clear, &conn_io);
    for (;;) {
        if (call(SOS_CALL_CONN_INFO, conn, ptr(&info), sizeof info) < 0 || info.state == SOS_CONN_FAILED ||
            info.state == SOS_CONN_ENDED)
            return failed(info.error[0] ? info.error : "the connection was closed");
        if (info.state == SOS_CONN_READY)
            return true;
        if (info.state == SOS_CONN_CLEAR) {
            if (!in_the_clear(&clear))
                return false;
        } else {
            wait_for(SOS_POLL_WRITE);
        }
        if (conn_stopped)
            return failed("stopped");
    }
}

void conn_close(void) {
    if (conn >= 0)
        call(SOS_CALL_CLOSE, conn, 0, 0);
    conn = -1;
}
