// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/script/script_http_ask.c: sos.http's request between the cores.

#include <stdlib.h>
#include <string.h>

#include "script/script_http_ask.h"
#include "test.h"

#define CAP 4096

// The bytes in a block of their own size, so that a read past them is a sanitizer's error.
static script_http_ask_t *copy(const uint8_t *data, size_t len) {
    script_http_ask_t *a = malloc(sizeof(*a) + len);
    memcpy(a->packed, data, len);
    return a;
}

static const char *const two[] = {"A: 1", "B: 2", NULL};
static const http_opts_t full = {
    .method = "PUT", .url = "https://example.com/x", .content_type = "text/plain", .headers = two,
    .body = "hello", .body_len = 5, .timeout_ms = 1234, .max_redirects = 3, .gzip = true,
};

TEST(a_request_comes_out_as_it_went_in) {
    uint8_t data[CAP];
    size_t len = script_http_pack(data, sizeof(data), &full);
    CHECK(len > 0);
    script_http_ask_t *a = copy(data, len);
    http_opts_t o;
    CHECK(script_http_unpack(a, len, &o));
    CHECK(!strcmp(o.method, "PUT"));
    CHECK(!strcmp(o.url, "https://example.com/x"));
    CHECK(!strcmp(o.content_type, "text/plain"));
    CHECK(!strcmp(o.headers[0], "A: 1"));
    CHECK(!strcmp(o.headers[1], "B: 2"));
    CHECK(o.headers[2] == NULL);
    CHECK(o.body == full.body);
    CHECK_EQ(o.body_len, 5);
    CHECK_EQ(o.timeout_ms, 1234);
    CHECK_EQ(o.max_redirects, 3);
    CHECK(o.gzip);
    CHECK(!o.allow_plain && !o.allow_downgrade);
    free(a);
}

TEST(a_plain_get_has_no_type_and_no_headers) {
    uint8_t data[CAP];
    http_opts_t get = {.method = "GET", .url = "https://example.com/"};
    size_t len = script_http_pack(data, sizeof(data), &get);
    script_http_ask_t *a = copy(data, len);
    http_opts_t o;
    CHECK(len > 0 && script_http_unpack(a, len, &o));
    CHECK(o.content_type == NULL);
    CHECK(o.headers[0] == NULL);
    CHECK(o.body == NULL && o.body_len == 0);
    free(a);
    get.content_type = "";                          // an empty one is still one
    len = script_http_pack(data, sizeof(data), &get);
    a = copy(data, len);
    CHECK(len > 0 && script_http_unpack(a, len, &o));
    CHECK(o.content_type && !*o.content_type);
    free(a);
}

TEST(one_that_does_not_fit_is_not_packed) {
    uint8_t data[CAP];
    size_t len = script_http_pack(data, sizeof(data), &full);
    CHECK_EQ(script_http_pack(data, len, &full), len);
    for (size_t cap = 0; cap < len; cap++)
        CHECK_EQ(script_http_pack(data, cap, &full), 0);
}

// Whatever core 1 left there: refused, or whole strings inside the bytes given.
TEST(a_damaged_request_is_refused_or_stays_inside) {
    uint8_t data[CAP];
    size_t len = script_http_pack(data, sizeof(data), &full);
    http_opts_t o;
    for (size_t cut = 0; cut < len; cut++) {        // cut anywhere: whole strings, or refused
        script_http_ask_t *a = copy(data, cut);
        if (script_http_unpack(a, cut, &o))
            CHECK(cut > 0 && data[cut - 1] == '\0');
        free(a);
    }
    script_http_ask_t *a = copy(data, len);
    a->packed[len - 1] = 'x';                       // the last string has no end
    CHECK(!script_http_unpack(a, len, &o));
    free(a);
    memset(data, 0, sizeof(data));                  // more header lines than there can be
    a = copy(data, sizeof(data));
    CHECK(!script_http_unpack(a, sizeof(data), &o));
    size_t most = sizeof(script_http_head_t) + 3 + SCRIPT_HTTP_HEADERS_MAX;
    CHECK(script_http_unpack(a, most, &o));
    CHECK(o.headers[SCRIPT_HTTP_HEADERS_MAX] == NULL);
    CHECK(!script_http_unpack(a, most + 1, &o));
    free(a);
}

TEST_MAIN(
    RUN(a_request_comes_out_as_it_went_in);
    RUN(a_plain_get_has_no_type_and_no_headers);
    RUN(one_that_does_not_fit_is_not_packed);
    RUN(a_damaged_request_is_refused_or_stays_inside);
)
