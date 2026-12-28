// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_session.c with anything as the server's side. Input: [read size][write size][mode]
// [bytes the server sends...]. mode: bit 0, every other read finds nothing yet; bit 1, every
// other write would block; bit 2, log in with a password; bit 3, QUIT halfway; bits 4-7, seconds
// the clock moves each step. Checked, whatever the server says:
//   - the session ends in bounded steps once the server closes;
//   - what goes out is whole lines of at most 512 bytes (but for the last, cut by the end);
//   - the password goes out at most once, as an AUTHENTICATE line of its own, after "AUTHENTICATE
//     PLAIN", and no copy is left when the session ends;
//   - its error is plain text on one line, and its nickname one a message can go to.

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "irc/irc_session.h"

#include "fuzz.h"

#define PW  "secret pw"
#define B64 "AGFsaWNlAHNlY3JldCBwdw=="

static const uint8_t *in;
static size_t in_len, rchunk, wchunk;
static unsigned mode, rcalls, wcalls;
static char out[1 << 17];
static size_t out_len;
static irc_session_t s;

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    if ((mode & 1) && (rcalls++ & 1))
        return 0;
    if (!in_len)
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

static void on_message(void *ctx, irc_msg_t *m) {
    (void)ctx;
    if (!*m->cmd || m->argc > IRC_ARGS_MAX)
        abort();
    // Answer some, as a client would, with the server's own words.
    const char *args[] = {m->source, m->arg[m->argc ? m->argc - 1 : 0]};
    (void)irc_session_send(&s, "PRIVMSG", args, 2);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    rchunk = 1 + fuzz_byte(&data, &size);
    wchunk = 1 + fuzz_byte(&data, &size);
    mode = fuzz_byte(&data, &size);
    rcalls = wcalls = 0;
    in = data;
    in_len = size;
    out_len = 0;
    out[0] = '\0';
    bool auth = mode & 4;
    static const irc_io_t io = {rd, wr, NULL, NULL};
    uint32_t now = 0xfffff000u;                         // the clock's count wraps on the way
    if (!irc_session_start(&s, &io, on_message, NULL, "sos", auth ? "alice" : NULL,
                           auth ? PW : NULL, auth ? strlen(PW) : 0, now))
        abort();
    size_t steps = 4 * size + 200;
    for (size_t i = 0; i < steps && s.st != IRC_S_DONE && s.st != IRC_S_FAILED; i++) {
        irc_session_step(&s, now);
        (void)irc_session_busy(&s, now);
        now += (mode >> 4) * 1000u;
        if ((mode & 8) && in_len < size / 2)
            irc_session_quit(&s, "bye", now);
        if (s.queue_len > sizeof(s.queue) || s.credit_ms > IRC_BURST * IRC_LINE_MS ||
            !irc_target_ok(s.nick))
            abort();
    }
    if (s.st != IRC_S_DONE && s.st != IRC_S_FAILED)
        abort();                                        // the input ran out: reads fail
    if (strpbrk(s.error, "\r\n\t\x1b") || (s.st == IRC_S_FAILED) != (s.error[0] != '\0'))
        abort();
    for (const char *p = out; *p;) {
        size_t n = strcspn(p, "\r\n");
        if (n > IRC_LINE_MAX || (p[n] && n == 0) || (p[n] == '\r' && p[n + 1] && p[n + 1] != '\n') ||
            p[n] == '\n')
            abort();
        p += n;
        p += strspn(p, "\r\n") > 2 ? 2 : strspn(p, "\r\n");
    }
    const char *quit = strstr(out, "\nQUIT :bye\r\n");
    if (quit && quit[strlen("\nQUIT :bye\r\n")])
        abort();                                        // it is the last line
    for (size_t i = 0; i < sizeof(s.sasl); i++)
        if (s.sasl[i])
            abort();
    for (size_t i = 0; i < sizeof(s.wire); i++)
        if (s.wire[i])
            abort();
    for (size_t i = 0; i < sizeof(s.queue); i++)
        if (s.queue[i])
            abort();
    // The server can't have sent it but by chance; the fuzzer's inputs that do say so in vain.
    if (!memmem(data, size, "AGFsaWNl", 8) && !memmem(data, size, "secret", 6)) {
        const char *first = strstr(out, "AGFsaWNl");
        if (first) {
            const char *line = first - 13;
            if (!auth || first - out < 33 || memcmp(line, "AUTHENTICATE ", 13) != 0 ||
                line[-1] != '\n' || strstr(first + 1, "AGFsaWNl"))
                abort();
            const char *asked = strstr(out, "AUTHENTICATE PLAIN\r\n");
            if (!asked || asked > first)
                abort();
        }
        if (strstr(out, "secret"))
            abort();
    }
    irc_session_wipe(&s);
    return 0;
}
