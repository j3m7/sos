// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Quoted-printable decoding (see mime.h, docs/design/email-mime.md §2).
//
// The state, by q->n: 0 nothing held; 1 "=" and q->blanks blanks; 2 "=X" (X in held[1]);
// 3 "=", blanks and a CR. The blanks after "=" are kept as a bitmap in held[1..2] (bit set: a
// tab) so they can be written out as they came; a 17th blank ends the wait (no soft break that
// long is real), and the "=" and its blanks pass through.

#include <string.h>

#include "proto/mime.h"

#define BLANKS_MAX 16

// Output gathered into small runs, so the sink isn't called once a byte.
typedef struct {
    uint8_t b[64];
    size_t n;
    mime_sink_t out;
    void *arg;
} obuf_t;

static void flush(obuf_t *o) {
    if (o->n) {
        o->out(o->arg, o->b, o->n);
        o->n = 0;
    }
}

static void put(obuf_t *o, uint8_t c) {
    o->b[o->n++] = c;
    if (o->n == sizeof(o->b))
        flush(o);
}

static int hex(uint8_t c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static void reset(mime_qp_t *q) {
    q->n = 0;
    q->blanks = 0;
    q->held[1] = q->held[2] = 0;
}

// Write out what's held, as written.
static void write_held(mime_qp_t *q, obuf_t *o) {
    if (!q->n)
        return;
    put(o, '=');
    if (q->n == 2) {
        put(o, q->held[1]);
    } else {
        unsigned bits = (unsigned)q->held[1] | (unsigned)q->held[2] << 8;
        for (unsigned i = 0; i < q->blanks; i++)
            put(o, bits >> i & 1u ? '\t' : ' ');
        if (q->n == 3)
            put(o, '\r');
    }
    reset(q);
}

// One byte while something is held: false if it doesn't continue the "=" sequence.
static bool step(mime_qp_t *q, obuf_t *o, uint8_t c) {
    switch (q->n) {
    case 1:
        if (!q->blanks && hex(c) >= 0) {
            q->held[1] = c;
            q->n = 2;
        } else if ((c == ' ' || c == '\t') && q->blanks < BLANKS_MAX) {
            if (c == '\t')
                q->held[1 + q->blanks / 8] |= (uint8_t)(1u << (q->blanks % 8));
            q->blanks++;
        } else if (c == '\n') {
            reset(q);                               // soft break
        } else if (c == '\r') {
            q->n = 3;
        } else {
            return false;
        }
        return true;
    case 2:
        if (hex(c) < 0)
            return false;
        put(o, (uint8_t)(hex(q->held[1]) << 4 | hex(c)));
        reset(q);
        return true;
    default:                                        // 3: "=", blanks, CR
        if (c != '\n')
            return false;
        reset(q);
        return true;
    }
}

void mime_qp_init(mime_qp_t *q) {
    memset(q, 0, sizeof(*q));
}

void mime_qp_feed(mime_qp_t *q, const uint8_t *in, size_t n, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    size_t i = 0;
    while (i < n) {
        if (!q->n) {
            // A run with no "=" goes to the sink as it is.
            const uint8_t *eq = memchr(in + i, '=', n - i);
            size_t run = eq ? (size_t)(eq - (in + i)) : n - i;
            if (run) {
                flush(&o);
                out(arg, in + i, run);
                i += run;
            }
            if (eq) {
                q->n = 1;
                i++;
            }
            continue;
        }
        if (!step(q, &o, in[i])) {
            write_held(q, &o);                      // then the byte is read afresh
            continue;
        }
        i++;
    }
    flush(&o);
}

void mime_qp_end(mime_qp_t *q, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    write_held(q, &o);
    flush(&o);
}
