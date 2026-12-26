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

TEST(a_timeout_is_bounded) {
    static const struct { uint32_t asked, given; } t[] = {
        {0, 0}, {1, 1}, {SCRIPT_HTTP_TIMEOUT_MAX, SCRIPT_HTTP_TIMEOUT_MAX},
        {SCRIPT_HTTP_TIMEOUT_MAX + 1, SCRIPT_HTTP_TIMEOUT_MAX}, {UINT32_MAX, SCRIPT_HTTP_TIMEOUT_MAX},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        uint8_t data[CAP];
        http_opts_t in = full, o;
        in.timeout_ms = t[i].asked;
        size_t len = script_http_pack(data, sizeof(data), &in);
        script_http_ask_t *a = copy(data, len);
        CHECK(script_http_unpack(a, len, &o));
        CHECK_EQ(o.timeout_ms, t[i].given);
        free(a);
    }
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

// A body as http_read() gives it: `steps` are what each call returns at most (0: nothing now; under
// 0: the end, or the failure, from then on), cut to what the caller has room for; the bytes count
// up from 0 (modulo 251, which no piece size divides), so that one lost, repeated or out of place
// shows.
typedef struct {
    const int *steps;
    size_t n, at;
    int left;                           // of the step at `at`
    uint32_t next;                      // the next byte's number
    unsigned calls;
} body_t;

static int body_read(void *from, void *buf, size_t len) {
    body_t *b = from;
    b->calls++;
    CHECK(len > 0);
    if (b->at >= b->n)
        return -1;
    if (b->steps[b->at] < 0)
        return -1;                      // and again at every later call
    if (b->steps[b->at] == 0) {
        b->at++;
        return 0;
    }
    if (!b->left)
        b->left = b->steps[b->at];
    int n = b->left < (int)len ? b->left : (int)len;
    for (int i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = (uint8_t)(b->next++ % 251u);
    b->left -= n;
    if (!b->left)
        b->at++;
    return n;
}

// The passes until the body's end: the pieces' sizes in `sizes` (up to `max`), each one's bytes
// checked. Returns how many pieces came; *waits counts the passes that gave none.
static size_t take_all(body_t *b, size_t cap, uint32_t *sizes, size_t max, unsigned *waits) {
    uint8_t *buf = malloc(cap);         // its own size: a write past a piece is a sanitizer's error
    uint32_t held = 0, seen = 0;
    size_t pieces = 0;
    *waits = 0;
    for (unsigned pass = 0; pass < 1000000; pass++) {
        script_http_piece_t p = script_http_piece(body_read, b, buf, cap, UINT32_MAX, &held);
        if (p == SCRIPT_HTTP_PIECE_WAIT) {
            CHECK(held < cap);
            ++*waits;
            continue;
        }
        if (p == SCRIPT_HTTP_PIECE_END) {
            CHECK_EQ(held, 0);
            break;
        }
        CHECK(held > 0 && held <= cap);
        for (uint32_t i = 0; i < held; i++)
            if (buf[i] != (uint8_t)((seen + i) % 251u)) {
                CHECK(!"a byte of the body is not in its place");
                break;
            }
        seen += held;
        if (pieces < max)
            sizes[pieces] = held;
        pieces++;
        held = 0;                       // given: the caller's part
    }
    CHECK_EQ(seen, b->next);            // all of it came, and nothing twice
    free(buf);
    return pieces;
}

TEST(a_piece_is_held_until_it_is_whole) {
    // What a decoder gives: any sizes, with nothing in between.
    static const int steps[] = {100, 0, 3000, 0, 0, 996, 500, 0, 4096, 0, 3000, 596, -1};
    body_t b = { .steps = steps, .n = sizeof(steps) / sizeof(steps[0]) };
    uint32_t sizes[8];
    unsigned waits;
    CHECK_EQ(take_all(&b, 4096, sizes, 8, &waits), 3);
    CHECK_EQ(sizes[0], 4096);
    CHECK_EQ(sizes[1], 4096);
    CHECK_EQ(sizes[2], 4096);
    CHECK_EQ(waits, 5);                 // one for each "nothing now", none of them a piece
}

TEST(the_last_piece_comes_at_the_end_whatever_its_size) {
    static const int steps[] = {4096, 0, 10, 0, 20, -1};
    body_t b = { .steps = steps, .n = sizeof(steps) / sizeof(steps[0]) };
    uint32_t sizes[4];
    unsigned waits;
    CHECK_EQ(take_all(&b, 4096, sizes, 4, &waits), 2);
    CHECK_EQ(sizes[0], 4096);
    CHECK_EQ(sizes[1], 30);

    // The end, or a failure, right after a partly filled piece: in the same pass, and the pass
    // after it says that nothing is left.
    static const int cut[] = {1, -1};
    body_t c = { .steps = cut, .n = 2 };
    uint8_t buf[16];
    uint32_t held = 0;
    CHECK_EQ(script_http_piece(body_read, &c, buf, sizeof(buf), UINT32_MAX, &held), SCRIPT_HTTP_PIECE_READY);
    CHECK_EQ(held, 1);
    held = 0;
    CHECK_EQ(script_http_piece(body_read, &c, buf, sizeof(buf), UINT32_MAX, &held), SCRIPT_HTTP_PIECE_END);
    CHECK_EQ(held, 0);
}

TEST(more_than_the_script_takes_is_given_at_once) {
    // max_body 100: 60 came and were taken, so 40 more are taken. The server sends 30, then 30,
    // and then nothing more with the connection open: the script hears of it now, not at a timeout.
    static const int steps[] = {30, 0, 30, 0, 0, 0, 0};
    body_t b = { .steps = steps, .n = sizeof(steps) / sizeof(steps[0]) };
    uint8_t buf[4096];
    uint32_t held = 0;
    CHECK_EQ(script_http_piece(body_read, &b, buf, sizeof(buf), 40, &held), SCRIPT_HTTP_PIECE_WAIT);
    CHECK_EQ(held, 30);                 // within what it takes: held
    CHECK_EQ(script_http_piece(body_read, &b, buf, sizeof(buf), 40, &held), SCRIPT_HTTP_PIECE_READY);
    CHECK_EQ(held, 60);
    CHECK_EQ(b.calls, 3);               // and nothing more is read into a piece that is refused

    // Exactly what it takes is not too much: it waits for the end like any other.
    static const int fits[] = {40, 0, -1};
    body_t f = { .steps = fits, .n = 3 };
    held = 0;
    CHECK_EQ(script_http_piece(body_read, &f, buf, sizeof(buf), 40, &held), SCRIPT_HTTP_PIECE_WAIT);
    CHECK_EQ(script_http_piece(body_read, &f, buf, sizeof(buf), 40, &held), SCRIPT_HTTP_PIECE_READY);
    CHECK_EQ(held, 40);

    // Nothing more is taken (the limit is reached): the first byte is one too many, the end is the end.
    static const int one[] = {0, 1, 0};
    body_t o = { .steps = one, .n = 3 };
    held = 0;
    CHECK_EQ(script_http_piece(body_read, &o, buf, sizeof(buf), 0, &held), SCRIPT_HTTP_PIECE_WAIT);
    CHECK_EQ(held, 0);
    CHECK_EQ(script_http_piece(body_read, &o, buf, sizeof(buf), 0, &held), SCRIPT_HTTP_PIECE_READY);
    CHECK_EQ(held, 1);
    static const int ends[] = {-1};
    body_t e = { .steps = ends, .n = 1 };
    held = 0;
    CHECK_EQ(script_http_piece(body_read, &e, buf, sizeof(buf), 0, &held), SCRIPT_HTTP_PIECE_END);

    // A full piece is a piece, however little of it is taken.
    static const int much[] = {9000, -1};
    body_t m = { .steps = much, .n = 2 };
    held = 0;
    CHECK_EQ(script_http_piece(body_read, &m, buf, sizeof(buf), 5000, &held), SCRIPT_HTTP_PIECE_READY);
    CHECK_EQ(held, 4096);
}

TEST(a_body_of_whole_pieces_and_an_empty_one) {
    static const int exact[] = {8192, -1};
    body_t b = { .steps = exact, .n = 2 };
    uint32_t sizes[4];
    unsigned waits;
    CHECK_EQ(take_all(&b, 4096, sizes, 4, &waits), 2);
    CHECK_EQ(sizes[0], 4096);
    CHECK_EQ(sizes[1], 4096);
    CHECK_EQ(waits, 0);
    CHECK_EQ(b.calls, 3);               // a full piece is given without asking for more

    static const int none[] = {0, 0, -1};
    body_t e = { .steps = none, .n = 3 };
    CHECK_EQ(take_all(&e, 4096, sizes, 4, &waits), 0);
    CHECK_EQ(waits, 2);                 // nothing held: the caller's own wait, as before
}

TEST(any_body_comes_whole_in_whole_pieces) {
    srand(20261225);
    for (int round = 0; round < 200; round++) {
        int steps[64];
        size_t n = 0, total = 0;
        while (n < 62) {
            int s = rand() % 5 == 0 ? 0 : 1 + rand() % (rand() % 3 ? 300 : 9000);
            steps[n++] = s;
            total += (size_t)s;
        }
        steps[n++] = -1;
        size_t cap = (size_t[]){7, 64, 512, 4096}[rand() % 4];
        body_t b = { .steps = steps, .n = n };
        static uint32_t sizes[100000];
        unsigned waits;
        size_t pieces = take_all(&b, cap, sizes, sizeof(sizes) / sizeof(sizes[0]), &waits);
        CHECK_EQ(pieces, (total + cap - 1) / cap);
        for (size_t i = 0; i + 1 < pieces; i++)
            if (sizes[i] != cap) {
                CHECK(!"a piece before the last is not whole");
                break;
            }
        if (pieces)
            CHECK_EQ(sizes[pieces - 1], total - (pieces - 1) * cap);
    }
}

TEST_MAIN(
    RUN(a_request_comes_out_as_it_went_in);
    RUN(a_timeout_is_bounded); RUN(a_plain_get_has_no_type_and_no_headers);
    RUN(one_that_does_not_fit_is_not_packed);
    RUN(a_damaged_request_is_refused_or_stays_inside);
    RUN(a_piece_is_held_until_it_is_whole);
    RUN(the_last_piece_comes_at_the_end_whatever_its_size);
    RUN(more_than_the_script_takes_is_given_at_once);
    RUN(a_body_of_whole_pieces_and_an_empty_one);
    RUN(any_body_comes_whole_in_whole_pieces);
)
