// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.http's request as it goes from core 1 to core 0 (LR_HTTP_REQUEST): packed into the payload,
// so that core 0 follows no pointer of core 1's but the body's, whose bytes it only copies (up to
// HTTP_BODY_MAX, more than a payload holds). Packed: lua_http_head_t, then the method, the URL, the
// content type and the header lines, each ending in NUL.

#ifndef SOS_LUA_HTTP_ASK_H
#define SOS_LUA_HTTP_ASK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/http.h"

#define LUA_HTTP_HEADERS_MAX 32         // extra request headers

typedef struct {
    const void *body;
    uint32_t body_len;
    uint32_t timeout_ms;
    uint8_t max_redirects;
    uint8_t has_type;                   // 0: no content type (an empty one is a header too)
} lua_http_head_t;

// Core 0's copy of a packed request, and the list of its header lines.
typedef struct {
    const char *headers[LUA_HTTP_HEADERS_MAX + 1];
    char packed[];
} lua_http_ask_t;

// *o into `out`: the bytes used, or 0 when it doesn't fit.
size_t lua_http_pack(uint8_t *out, size_t cap, const http_opts_t *o);
// The `len` bytes of ask->packed as *o, which points into *ask. False unless they are a whole
// request, whatever else they may be.
bool lua_http_unpack(lua_http_ask_t *ask, size_t len, http_opts_t *o);

#endif
