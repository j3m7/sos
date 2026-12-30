// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Base64 decoding (see mime.h, docs/design/email-mime.md §2). b->q holds the letters' 6-bit
// values. A short quantum is decoded when the "=" that ends the data comes, or at the end;
// the bits a short quantum leaves over are dropped, whatever they are.

#include <string.h>

#include "proto/mime.h"

static int value(uint8_t c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

// The bytes the held letters make: 3 for a whole quantum, fewer for a short one.
static size_t quantum(const mime_b64_t *b, uint8_t *o) {
    if (b->n < 2)
        return 0;
    o[0] = (uint8_t)(b->q[0] << 2 | b->q[1] >> 4);
    if (b->n < 3)
        return 1;
    o[1] = (uint8_t)((b->q[1] & 0x0f) << 4 | b->q[2] >> 2);
    if (b->n < 4)
        return 2;
    o[2] = (uint8_t)((b->q[2] & 0x03) << 6 | b->q[3]);
    return 3;
}

void mime_b64_init(mime_b64_t *b) {
    memset(b, 0, sizeof(*b));
}

void mime_b64_feed(mime_b64_t *b, const uint8_t *in, size_t n, mime_sink_t out, void *arg) {
    uint8_t buf[96];                // a multiple of 3
    size_t k = 0;
    for (size_t i = 0; i < n && !b->done; i++) {
        if (in[i] == '=') {
            b->done = true;
        } else {
            int v = value(in[i]);
            if (v < 0)
                continue;
            b->q[b->n++] = (uint8_t)v;
            if (b->n < 4)
                continue;
        }
        k += quantum(b, buf + k);
        b->n = 0;
        if (k == sizeof(buf)) {
            out(arg, buf, k);
            k = 0;
        }
    }
    if (k)
        out(arg, buf, k);
}

void mime_b64_end(mime_b64_t *b, mime_sink_t out, void *arg) {
    uint8_t buf[3];
    size_t k = quantum(b, buf);
    b->n = 0;
    if (k)
        out(arg, buf, k);
}
