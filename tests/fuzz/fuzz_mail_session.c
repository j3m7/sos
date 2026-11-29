// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/session.c with anything as the server's side. Input: [read size][write size][mode]
// [bytes the server sends...]. mode: bit 0, every other read finds nothing yet; bit 1, every
// other write would block (backpressure, partial lines); bits 2-7, seconds the clock moves each
// step (so the silence limit and the login deadline are reached). Checked, whatever the server
// says:
//   - the session ends (done, failed, or ready, one STATUS with a literal, then logged out) in
//     bounded steps;
//   - the credentials go out at most once, and only right after "AUTHENTICATE PLAIN" (in its
//     line, with SASL-IR) or as a line of their own after a "+";
//   - once the session ends, the client's copies of the credentials (the encoded line and the
//     output buffer) are wiped;
//   - the texts it keeps are printable ASCII.

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "mail/session.h"

#include "fuzz.h"

#define USER "me@example.com"
#define PW   "secret pw"
#define B64  "AG1lQGV4YW1wbGUuY29tAHNlY3JldCBwdw=="

static const uint8_t *in;
static size_t in_len, rchunk, wchunk;
static unsigned mode, rcalls, wcalls;
static char out[1 << 16];
static size_t out_len;

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    if ((mode & 1) && (rcalls++ & 1))
        return 0;
    if (in_len == 0)
        return -1;
    size_t n = in_len < cap ? in_len : cap;
    if (n > rchunk)
        n = rchunk;
    memcpy(buf, in, n);
    in += n;
    in_len -= n;
    return (int)n;
}

static int wr(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    if ((mode & 2) && (wcalls++ & 1))
        return 0;
    if (n > wchunk)
        n = wchunk;
    if (n > sizeof(out) - 1 - out_len)
        return -1;
    memcpy(out + out_len, buf, n);
    out_len += n;
    out[out_len] = '\0';
    return (int)n;
}

static bool printable(const char *s) {
    for (; *s; s++)
        if (*s < ' ' || *s > '~')
            return false;
    return true;
}

static mail_session_t s;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    rchunk = 1 + fuzz_byte(&data, &size) % 64;
    wchunk = 1 + fuzz_byte(&data, &size) % 64;
    mode = fuzz_byte(&data, &size);
    rcalls = wcalls = 0;
    uint32_t tick = (mode >> 2) * 1000u;
    in = data;
    in_len = size;
    out_len = 0;
    out[0] = '\0';
    static const mail_io_t io = {rd, wr, NULL};
    uint32_t now = 0;
    if (!mail_session_start(&s, &io, USER, PW, strlen(PW), now))
        abort();
    bool logged_out = false, worked = false;
    static const imap_handler_t work = {0};         // the data itself isn't the point here
    for (size_t i = 0; i < 8 * size + 200; i++) {
        mail_state_t st = mail_session_step(&s, now);
        now += tick;
        if (st == MAIL_S_READY && !worked) {
            // One command of the caller's, with a synchronizing literal (8-bit name), so the
            // busy state, the wait for "+" and a refusal before the literal are reached.
            worked = true;
            mail_session_handler(&s, &work, NULL);
            imap_cmd_t *c = mail_session_command(&s, "STATUS");
            if (!c)
                abort();
            imap_cmd_string(c, "caf\xc3\xa9", 5);
            imap_cmd_raw(c, "(MESSAGES UNSEEN)");
            if (!mail_session_send(&s, now) && s.st != MAIL_S_FAILED)
                abort();
        } else if (st == MAIL_S_READY && !logged_out) {
            mail_session_logout(&s, now);
            logged_out = true;
        }
        if (st == MAIL_S_DONE || st == MAIL_S_FAILED)
            break;
    }
    if (s.st != MAIL_S_DONE && s.st != MAIL_S_FAILED)
        abort();                                    // the input ran out: reads fail, so it ends
    // The client's own copies are wiped (the parser's buffers hold the server's bytes, which may
    // repeat anything, so they aren't searched).
    for (size_t i = 0; i < sizeof(s.sasl); i++)
        if (s.sasl[i])
            abort();
    for (size_t i = 0; i < sizeof(s.out); i++)
        if (s.out[i])
            abort();
    if (!printable(mail_session_error(&s)) || !printable(mail_session_alert(&s)))
        abort();
    // The credentials went out at most once, in an AUTHENTICATE line or alone on a line.
    const char *first = strstr(out, B64);
    if (first) {
        if (strstr(first + 1, B64))
            abort();
        bool in_line = first - out >= 19 && !memcmp(first - 19, "AUTHENTICATE PLAIN ", 19);
        bool alone = first == out || first[-1] == '\n';
        if (!in_line && !alone)
            abort();
        // The line ends there, or was cut off there (the session failed while the transport
        // held back the rest).
        const char *after = first + strlen(B64);
        if (*after && strncmp(after, "\r\n", strlen(after) < 2 ? strlen(after) : 2) != 0)
            abort();
    }
    if (memmem(out, out_len, PW, strlen(PW)))
        abort();
    mail_session_wipe(&s);
    return 0;
}
