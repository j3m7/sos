// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/httpd/http_req.c: what anyone on the network sends the web server. The first byte is the
// size of the pieces the rest arrives in. Checked: the pieces don't change the answer; a head
// that is taken has a target of printable ASCII inside the buffer; a refusal has a status the
// server knows. The target goes on to httpd_path.c, as in the server.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "httpd/http_req.h"
#include "httpd/httpd_path.h"

static size_t feed(http_req_t *r, const uint8_t *data, size_t size, size_t piece) {
    http_req_init(r);
    size_t used = 0;
    while (used < size && r->state == HTTP_REQ_MORE) {
        size_t n = size - used < piece ? size - used : piece;
        size_t k = http_req_feed(r, data + used, n);
        if (k > n || (k < n && r->state == HTTP_REQ_MORE))
            abort();
        used += k;
    }
    return used;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static http_req_t r, whole;
    static httpd_path_t p;
    size_t piece = (size_t)fuzz_byte(&data, &size) + 1;
    size_t used = feed(&r, data, size, piece);
    if (feed(&whole, data, size, size) != used || whole.state != r.state ||
        whole.status != r.status || whole.head != r.head)
        abort();
    if (r.len > HTTP_REQ_HEAD_MAX || used > HTTP_REQ_HEAD_MAX + HTTP_REQ_BLANKS_MAX + 2)
        abort();
    if (r.state == HTTP_REQ_REFUSED && r.status != 400 && r.status != 405 && r.status != 414 &&
        r.status != 431 && r.status != 505)
        abort();
    if (r.state != HTTP_REQ_DONE)
        return 0;
    if (r.target <= r.buf || r.target >= r.buf + r.len || strcmp(r.target, whole.target))
        abort();
    for (const char *t = r.target; *t; t++)
        if (*t <= ' ' || *t >= 0x7F)
            abort();
    httpd_path_parse(r.target, &p);
    return 0;
}
