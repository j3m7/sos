// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/smtp.c with anything as the server's side. Input: [read size][write size][mode]
// [bytes the server sends...]. Read size's bit 7: the greeting was had in the clear, the session
// starts with EHLO (smtp_start_greeted()). mode: bit 0, every other read finds nothing yet; bit 1, every
// other write would block; bit 2, the message's source refuses at its end (the hash check of
// email-send.md §7); bits 3-7, seconds the clock moves each step. Checked, whatever the server
// says:
//   - the session ends in bounded steps (logged in, one message, QUIT; or failed);
//   - the credentials go out at most once each: PLAIN's only after "AUTH PLAIN ", LOGIN's only
//     alone on a line; the password itself never;
//   - once the session ends, the engine's copies (sasl, login_user, sasl2, out) are wiped;
//   - a message whose source refused never gets its final dot, and is never "sent";
//   - "sent" only after the final dot went out; the texts kept are printable;
//   - a dot written and no answer to it taken means "maybe sent", never "not sent";
//   - a refused recipient means no DATA went out.

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "proto/smtp.h"

#include "fuzz.h"

#define USER "me@example.com"
#define PW   "secret pw"
#define PLAIN_B64 "AG1lQGV4YW1wbGUuY29tAHNlY3JldCBwdw=="
#define USER_B64  "bWVAZXhhbXBsZS5jb20="
#define PW_B64    "c2VjcmV0IHB3"
static const char message[] = "Subject: x\r\n\r\n.dot\r\nbody\r\n";

static const uint8_t *in;
static size_t in_len, rchunk, wchunk;
static unsigned mode, rcalls, wcalls;
static char out[1 << 16];
static size_t out_len;
static size_t msg_pos;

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

static int src_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t n = sizeof(message) - 1 - msg_pos;
    if (n > cap)
        n = cap;
    memcpy(buf, &message[msg_pos], n);
    msg_pos += n;
    return (int)n;
}

static const char *src_check(void *ctx) {
    (void)ctx;
    return (mode & 4) ? "changed" : NULL;
}

static bool printable(const char *s) {
    for (; *s; s++)
        if (*s < ' ' || *s > '~')
            return false;
    return true;
}

static bool zero(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i])
            return false;
    return true;
}

// `what` appears at most once in out, and only right after `prefix` (or alone on a line when
// prefix is NULL), its line ending there or cut off there.
static void once(const char *what, const char *prefix) {
    const char *first = strstr(out, what);
    if (!first)
        return;
    if (strstr(first + 1, what))
        abort();
    if (prefix) {
        size_t k = strlen(prefix);
        if ((size_t)(first - out) < k || memcmp(first - k, prefix, k))
            abort();
    } else if (first != out && first[-1] != '\n') {
        abort();
    }
    const char *after = first + strlen(what);
    if (*after && strncmp(after, "\r\n", strlen(after) < 2 ? strlen(after) : 2) != 0)
        abort();
}

static smtp_t s;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t first = fuzz_byte(&data, &size);
    rchunk = 1 + first % 64;
    wchunk = 1 + fuzz_byte(&data, &size) % 64;
    mode = fuzz_byte(&data, &size);
    rcalls = wcalls = 0;
    uint32_t tick = (mode >> 3) * 5000u;
    in = data;
    in_len = size;
    out_len = 0;
    out[0] = '\0';
    msg_pos = 0;
    static const mail_io_t io = {rd, wr, NULL};
    uint32_t now = 0;
    if (!(first & 0x80 ? smtp_start_greeted : smtp_start)(&s, &io, USER, PW, strlen(PW),
                                                          "example.com", now))
        abort();
    static const char *const rcpt[] = {"ana@example.com", "bo@example.org"};
    smtp_envelope_t env = {.from = USER, .rcpt = rcpt, .nrcpt = 2, .size = sizeof(message) - 1};
    smtp_body_t body = {src_read, src_check, NULL};
    bool sent_one = false, quit = false, sent = false;
    for (size_t i = 0; i < 8 * size + 400; i++) {
        smtp_state_t st = smtp_step(&s, now);
        now += tick;
        if (st == SMTP_S_READY && !sent_one) {
            sent_one = true;
            if (!smtp_send(&s, &env, &body, now) && s.st == SMTP_S_READY)
                quit = false;                   // SIZE refused it: just quit
        } else if (st == SMTP_S_READY && !quit) {
            if (smtp_outcome(&s) == SMTP_SENT)
                sent = true;
            smtp_quit(&s, now);
            quit = true;
        }
        if (st == SMTP_S_DONE || st == SMTP_S_FAILED)
            break;
    }
    if (s.st != SMTP_S_DONE && s.st != SMTP_S_FAILED)
        abort();
    if (!zero(s.sasl, sizeof(s.sasl)) || !zero(s.sasl2, sizeof(s.sasl2)) ||
        !zero(s.login_user, sizeof(s.login_user)) || (s.st == SMTP_S_FAILED && !zero(s.out, sizeof(s.out))))
        abort();
    if (!printable(smtp_error(&s)) || !printable(smtp_text(&s)))
        abort();
    once(PLAIN_B64, "AUTH PLAIN ");
    once(USER_B64, NULL);
    once(PW_B64, NULL);
    if (memmem(out, out_len, PW, strlen(PW)))
        abort();
    // The final dot: a "." line after DATA's line.
    const char *data_line = strstr(out, "\r\nDATA\r\n");
    bool dot = data_line && strstr(data_line + 8, "\r\n.\r\n") != NULL;
    if ((mode & 4) && (dot || smtp_outcome(&s) == SMTP_SENT || sent))
        abort();
    if ((sent || smtp_outcome(&s) == SMTP_SENT) && !dot)
        abort();
    // The dot reached the transport: "not sent" only if the server refused the message there
    // (an answer to the dot), never because the session ended without one.
    if (dot && smtp_outcome(&s) == SMTP_NOT_SENT && smtp_refused_at(&s) != SMTP_S_DOT)
        abort();
    if (smtp_refused(&s) >= 0 && strstr(out, "\r\nDATA\r\n"))
        abort();
    return 0;
}
