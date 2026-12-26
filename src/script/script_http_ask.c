// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.http's request, packed and unpacked: see script_http_ask.h.

#include "script/script_http_ask.h"

#include <string.h>

// `s` with its NUL at out[*at]; false when it doesn't fit.
static bool put(uint8_t *out, size_t cap, size_t *at, const char *s) {
    size_t n = strlen(s) + 1;
    if (n > cap - *at)
        return false;
    memcpy(out + *at, s, n);
    *at += n;
    return true;
}

size_t script_http_pack(uint8_t *out, size_t cap, const http_opts_t *o) {
    script_http_head_t h = {
        .body = o->body,
        .body_len = (uint32_t)o->body_len,
        .timeout_ms = o->timeout_ms,
        .max_redirects = o->max_redirects,
        .has_type = o->content_type != NULL,
        .gzip = o->gzip,
    };
    size_t at = sizeof(h);
    if (cap < at || o->body_len > UINT32_MAX)
        return 0;
    memcpy(out, &h, sizeof(h));
    if (!put(out, cap, &at, o->method) || !put(out, cap, &at, o->url) ||
        !put(out, cap, &at, o->content_type ? o->content_type : ""))
        return 0;
    for (const char *const *l = o->headers; l && *l; l++)
        if (!put(out, cap, &at, *l))
            return 0;
    return at;
}

// The next string, or NULL when there isn't a whole one.
static const char *take(const char *in, size_t len, size_t *at) {
    const char *s = in + *at, *nul = memchr(s, '\0', len - *at);
    if (!nul)
        return NULL;
    *at = (size_t)(nul - in) + 1;
    return s;
}

bool script_http_unpack(script_http_ask_t *ask, size_t len, http_opts_t *o) {
    script_http_head_t h;
    if (len < sizeof(h))
        return false;
    memcpy(&h, ask->packed, sizeof(h));
    size_t at = sizeof(h);
    const char *method = take(ask->packed, len, &at);
    const char *url = method ? take(ask->packed, len, &at) : NULL;
    const char *type = url ? take(ask->packed, len, &at) : NULL;
    if (!type)
        return false;
    size_t n = 0;
    while (at < len) {
        if (n == SCRIPT_HTTP_HEADERS_MAX || !(ask->headers[n] = take(ask->packed, len, &at)))
            return false;
        n++;
    }
    ask->headers[n] = NULL;
    *o = (http_opts_t){
        .method = method,
        .url = url,
        .content_type = h.has_type ? type : NULL,
        .headers = ask->headers,
        .body = h.body,
        .body_len = h.body_len,
        .timeout_ms = h.timeout_ms < SCRIPT_HTTP_TIMEOUT_MAX ? h.timeout_ms : SCRIPT_HTTP_TIMEOUT_MAX,
        .max_redirects = h.max_redirects,
        .gzip = h.gzip != 0,
    };
    return true;
}

script_http_piece_t script_http_piece(int (*read)(void *from, void *buf, size_t len), void *from,
                                      uint8_t *buf, size_t cap, uint32_t room, uint32_t *held) {
    while (*held < cap && *held <= room) {
        int n = read(from, buf + *held, cap - *held);
        if (n == 0)
            return SCRIPT_HTTP_PIECE_WAIT;
        if (n < 0)                      // what came before the end, or the failure, is given first
            return *held ? SCRIPT_HTTP_PIECE_READY : SCRIPT_HTTP_PIECE_END;
        *held += (uint32_t)n;
    }
    return SCRIPT_HTTP_PIECE_READY;
}
