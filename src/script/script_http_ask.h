// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.http's request as it goes from core 1 to core 0 (LR_HTTP_REQUEST): packed into the payload,
// so that core 0 follows no pointer of core 1's but the body's, whose bytes it only copies (up to
// HTTP_BODY_MAX, more than a payload holds). Packed: script_http_head_t, then the method, the URL, the
// content type and the header lines, each ending in NUL.

#ifndef SOS_SCRIPT_HTTP_ASK_H
#define SOS_SCRIPT_HTTP_ASK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/http.h"

#define SCRIPT_HTTP_HEADERS_MAX 32         // extra request headers
#define SCRIPT_HTTP_TIMEOUT_MAX 600000     // ms: a request's `timeout` at most

typedef struct {
    const void *body;
    uint32_t body_len;
    uint32_t timeout_ms;
    uint8_t max_redirects;
    uint8_t has_type;                   // 0: no content type (an empty one is a header too)
    uint8_t gzip;                       // http_opts_t.gzip
} script_http_head_t;

// Core 0's copy of a packed request, and the list of its header lines.
typedef struct {
    const char *headers[SCRIPT_HTTP_HEADERS_MAX + 1];
    char packed[];
} script_http_ask_t;

// *o into `out`: the bytes used, or 0 when it doesn't fit.
size_t script_http_pack(uint8_t *out, size_t cap, const http_opts_t *o);
// The `len` bytes of ask->packed as *o, which points into *ask. False unless they are a whole
// request, whatever else they may be. A timeout over SCRIPT_HTTP_TIMEOUT_MAX comes out as that.
bool script_http_unpack(script_http_ask_t *ask, size_t len, http_opts_t *o);

// A response's body for the script (LR_HTTP_READ), a piece at a time and a pass of core 0's loop at
// a time. Every piece but the last is a whole `cap`: a download writes each one to the card as it
// comes, and a write that isn't a whole block of the file system there costs several times one
// that is (docs/design/http-gzip.md §7). A compressed body comes out of its decoder in pieces of
// any size, so a piece is held until it is full.
typedef enum {
    SCRIPT_HTTP_PIECE_WAIT,             // not full, and more may come: again next pass
    SCRIPT_HTTP_PIECE_READY,            // buf[0..*held) is the next piece: full, the body's last, or too much
    SCRIPT_HTTP_PIECE_END,              // nothing is held, and the body has ended or failed
} script_http_piece_t;

// `read` is http_read() on `from`: the bytes it put at `buf`, 0 for none now, under 0 once the
// body has ended or failed. *held is the caller's, kept between passes: 0 before a body's first
// pass and after each piece it gave. `room` is how much more of the body the script takes (its
// `max_body`, less what it has): a piece that is already more than that is given as it is, since
// the script refuses it whatever follows, and must not wait for a server that sends no more.
script_http_piece_t script_http_piece(int (*read)(void *from, void *buf, size_t len), void *from,
                                      uint8_t *buf, size_t cap, uint32_t room, uint32_t *held);

#endif
