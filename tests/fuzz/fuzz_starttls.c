// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/starttls.c with anything as the server's side. Input: [read size][write size][mode]
// [bytes the server sends...]. mode: bit 0, every other read finds nothing yet; bit 1, every
// other write would block. Checked, whatever the server says:
//   - it ends in bounded steps;
//   - what goes out is a beginning of the two fixed lines, and nothing else;
//   - it agrees only when both went out whole, the server said STARTTLS and 220, and every byte
//     read was used: the last one read is the end of the line that agreed;
//   - the error is printable, and there is one exactly when it failed.

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "proto/starttls.h"

#include "fuzz.h"

static const char lines[] = "EHLO [127.0.0.1]\r\nSTARTTLS\r\n";
static const uint8_t *in, *start;
static size_t in_len, rchunk, wchunk, out_len;
static unsigned mode, rcalls, wcalls;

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
    if (out_len + n > sizeof(lines) - 1 || memcmp(lines + out_len, buf, n))
        abort();
    out_len += n;
    return (int)n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static starttls_t s;
    rchunk = 1 + fuzz_byte(&data, &size) % 160;
    wchunk = 1 + fuzz_byte(&data, &size) % 32;
    mode = fuzz_byte(&data, &size);
    rcalls = wcalls = 0;
    out_len = 0;
    in = start = data;
    in_len = size;
    static const mail_io_t io = {rd, wr, NULL};
    starttls_start(&s, &io);
    starttls_state_t st = STARTTLS_GREETING;
    for (size_t i = 0; i < 4 * size + 200 && st != STARTTLS_GO && st != STARTTLS_FAILED; i++)
        st = starttls_step(&s);
    if (st != STARTTLS_GO && st != STARTTLS_FAILED)
        abort();
    const char *e = starttls_error(&s);
    if ((st == STARTTLS_FAILED) != (e[0] != '\0'))
        abort();
    for (; *e; e++)
        if (*e < ' ' || *e > '~')
            abort();
    if (st == STARTTLS_GO) {
        size_t used = (size_t)(in - start);
        if (out_len != sizeof(lines) - 1 || !used || start[used - 1] != '\n')
            abort();
        const uint8_t *nl = used > 1 ? memrchr(start, '\n', used - 1) : NULL;
        const uint8_t *line = nl ? nl + 1 : start;
        if (used - (size_t)(line - start) < 4 || memcmp(line, "220", 3))
            abort();
        bool said = false;
        for (size_t i = 0; i + 8 <= used; i++)
            said |= strncasecmp((const char *)start + i, "STARTTLS", 8) == 0;
        if (!said)
            abort();
    }
    return 0;
}
