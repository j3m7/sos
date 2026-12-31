// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A gzip answer through http_read() (src/net/http.c, docs/design/http-gzip.md): asked for only
// with http_opts_t.gzip and a decoder's memory, the data out whatever pieces the answer comes
// in and whatever the caller's buffer, damage and a cut said at the end. The connection is a
// fake that plays a script; the compressed bodies are made here by files/gzw.c.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "files/gz.h"
#include "files/gzw.h"
#include "net/http.h"
#include "pico/time.h"
#include "time/tzshow.h"
#include "tls/tls.h"

#include "test.h"
#include "unz_late.h"

static uint64_t now_us = 1000000;
uint64_t time_us_64(void) { return now_us; }

static size_t heap_free_now = 8u << 20, heap_largest_now = 8u << 20;
size_t heap_free(void) { return heap_free_now; }
size_t heap_largest_free(void) { return heap_largest_now; }

// --- the connection: each one opened plays the next answer ------------------------------------------

typedef struct {
    uint8_t *bytes;
    size_t len;
    bool reset;                 // ends without close_notify
    bool stall;                 // doesn't end: nothing more comes
} answer_t;

static answer_t answers[4];
static unsigned n_answers, opened;
static size_t sent, piece = 1024;           // of the answer being played; bytes per tls_read()
static char asked[4][2048];                 // the request each connection got
static size_t asked_len[4];

struct tls_conn { int unused; };
static struct tls_conn conn;
static tls_stats_t stats;

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms,
                        tls_use_t use) {
    (void)host; (void)port; (void)o; (void)timeout_ms; (void)use;
    opened++;
    sent = 0;
    return &conn;
}
tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o,
                           uint32_t timeout_ms, tls_use_t use) {
    return tls_open_ex(host, port, o, timeout_ms, use);
}
static const answer_t *playing(void) { return &answers[opened - 1]; }
bool tls_is_plain(const tls_conn_t *c) { (void)c; return false; }
tls_state_t tls_poll(tls_conn_t *c) {
    (void)c;
    if (sent < playing()->len || playing()->stall)
        return TLS_READY;
    return playing()->reset ? TLS_FAILED : TLS_CLOSED;
}
int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    (void)c;
    size_t *n = &asked_len[opened - 1];
    if (*n + len < sizeof(asked[0])) {
        memcpy(asked[opened - 1] + *n, buf, len);
        *n += len;
        asked[opened - 1][*n] = '\0';
    }
    return (int)len;
}
const char *tls_error(const tls_conn_t *c) { (void)c; return "reset"; }
void tls_close(tls_conn_t *c) { (void)c; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { (void)c; return &stats; }
int tls_read(tls_conn_t *c, void *buf, size_t len) {
    (void)c;
    const answer_t *a = playing();
    if (sent == a->len)
        return a->stall ? 0 : -1;
    size_t n = a->len - sent;
    n = n < len ? n : len;
    n = n < piece ? n : piece;
    memcpy(buf, a->bytes + sent, n);
    sent += n;
    return (int)n;
}

// The command half of http.c isn't run here.
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us) { (void)sh; (void)classes; (void)until_us; }
void shell_job_wait_room(shell_t *sh, uint64_t until_us) { (void)sh; (void)until_us; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_failed(shell_t *sh) { (void)sh; }
int shell_write_space(shell_t *sh) { (void)sh; return 4096; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_ewrite(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_eprintf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }
bool log_quota_take(log_quota_t *q, unsigned per_sec) { (void)q; (void)per_sec; return true; }
unsigned log_quota_dropped(log_quota_t *q) { (void)q; return 0; }
void tzshow(int64_t t, int form, char *buf, unsigned len) { (void)t; (void)form; snprintf(buf, len, "-"); }

// --- bodies and answers -------------------------------------------------------------------------------

typedef struct {
    uint8_t *p;
    size_t len, cap;
} buf_t;

static void put(buf_t *b, const void *p, size_t n) {
    if (!n)
        return;
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2 + 64;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

// Text that compresses about as a page does: words from a short list, in an order that doesn't
// repeat soon.
static buf_t text(size_t len) {
    static const char *const words[] = {"<div class=\"mw-body\">", "the", "Raspberry", "Pi", "of",
        "</div>", "<a href=\"/wiki/", "\">", "computer", "and", "</a>", "\n", "2012", "board"};
    buf_t b = {0};
    uint32_t x = 12345;
    while (b.len < len) {
        x = x * 1103515245u + 12345u;
        const char *w = words[(x >> 16) % (sizeof(words) / sizeof(words[0]))];
        put(&b, w, strlen(w));
        put(&b, " ", 1);
    }
    b.len = len;
    return b;
}

static buf_t gzip_of(const uint8_t *in, size_t len) {
    buf_t r = {0};
    uint8_t out[4096];
    gzw_t w;
    CHECK(gzw_init(&w, 6));
    const uint8_t *p = in;
    size_t left = len;
    while (!gzw_done(&w)) {
        size_t made = 0;
        CHECK(gzw_feed(&w, &p, &left, true, out, sizeof(out), &made));
        put(&r, out, made);
    }
    gzw_end(&w);
    return r;
}

// The answer `head` (its header lines, each ending in CR LF) with `body`: with its length, or
// (chunk > 0) in chunks of that size.
static void answer(const char *head, const uint8_t *body, size_t len, size_t chunk) {
    buf_t b = {0};
    char line[64];
    put(&b, head, strlen(head));
    if (chunk) {
        put(&b, "Transfer-Encoding: chunked\r\n\r\n", 30);
        for (size_t at = 0; at < len; at += chunk) {
            size_t n = len - at < chunk ? len - at : chunk;
            put(&b, line, (size_t)snprintf(line, sizeof(line), "%zx\r\n", n));
            put(&b, body + at, n);
            put(&b, "\r\n", 2);
        }
        put(&b, "0\r\n\r\n", 5);
    } else {
        put(&b, line, (size_t)snprintf(line, sizeof(line), "Content-Length: %zu\r\n\r\n", len));
        put(&b, body, len);
    }
    answers[n_answers++] = (answer_t){b.p, b.len, false, false};
}

// The answer `head` and, after its blank line, `body` with no length: the close ends it.
static void answer_to_close(const char *head, const uint8_t *body, size_t len, bool reset) {
    buf_t b = {0};
    put(&b, head, strlen(head));
    put(&b, "\r\n", 2);
    put(&b, body, len);
    answers[n_answers++] = (answer_t){b.p, b.len, reset, false};
}

static uint64_t idle_step_us = 1000;        // the clock, per read that had nothing
static const char *method = "GET";

static void script_reset(void) {
    for (unsigned i = 0; i < n_answers; i++)
        free(answers[i].bytes);
    memset(answers, 0, sizeof(answers));
    memset(asked_len, 0, sizeof(asked_len));
    n_answers = opened = 0;
    piece = 1024;
    idle_step_us = 1000;
    method = "GET";
    heap_free_now = heap_largest_now = 8u << 20;
}

#define OK_GZIP "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Encoding: gzip\r\n"
#define OK_PLAIN "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"

static http_req_t *start(bool gzip, unsigned redirects) {
    const char *err = NULL;
    http_opts_t o = {.method = method, .url = "https://www.example/", .gzip = gzip,
                     .max_redirects = (uint8_t)redirects};
    http_req_t *r = http_start(&o, &err);
    CHECK(r != NULL);
    return r;
}

// Read the body with a buffer of `cap` bytes, at most `limit` bytes of it. What came, and *end:
// HTTP_DONE or HTTP_FAILED, or HTTP_BODY if the limit stopped it.
static buf_t read_all(http_req_t *r, size_t cap, size_t limit, http_state_t *end) {
    buf_t got = {0};
    uint8_t *buf = malloc(cap);
    *end = HTTP_BODY;
    for (int idle = 0; idle < 20000 && got.len < limit;) {
        int n = http_read(r, buf, cap);
        if (n < 0) {
            *end = http_poll(r);
            break;
        }
        CHECK(n <= (int)cap);
        if (n == 0) {
            idle++;
            now_us += idle_step_us;
            continue;
        }
        idle = 0;
        put(&got, buf, (size_t)n);
    }
    free(buf);
    return got;
}

static bool same(buf_t a, const uint8_t *p, size_t len) {
    return a.len == len && (len == 0 || !memcmp(a.p, p, len));
}

static void expect_damaged(const char *what, const char *why);

// --- the tests ------------------------------------------------------------------------------------------

TEST(a_gzip_answer_comes_out_as_its_data_whatever_the_pieces) {
    buf_t page = text(20000);
    buf_t gz = gzip_of(page.p, page.len);
    CHECK(gz.len < page.len / 3);
    static const size_t pieces[] = {1, 7, 333, 1024, 5000}, caps[] = {1, 3, 64, 4096, 100000};
    static const size_t chunks[] = {0, 1, 100, 4096};
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++)
        for (size_t i = 0; i < sizeof(pieces) / sizeof(pieces[0]); i++)
            for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); k++) {
                script_reset();
                answer(OK_GZIP, gz.p, gz.len, chunks[c]);
                piece = pieces[i];
                http_req_t *r = start(true, 0);
                http_state_t end;
                buf_t got = read_all(r, caps[k], SIZE_MAX, &end);
                if (end != HTTP_DONE || !same(got, page.p, page.len))
                    printf("  chunks of %zu, pieces of %zu, a buffer of %zu: %zu bytes, %s\n",
                           chunks[c], pieces[i], caps[k], got.len, http_error(r));
                CHECK(end == HTTP_DONE && same(got, page.p, page.len));
                CHECK(http_decoded(r));
                CHECK(strstr(asked[0], "\r\nAccept-Encoding: gzip\r\n") != NULL);
                CHECK(strstr(asked[0], "identity") == NULL);
                http_close(r);
                free(got.p);
                CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
                CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
            }
    free(page.p);
    free(gz.p);
}

TEST(a_caller_that_does_not_ask_gets_what_the_server_sent) {
    buf_t page = text(5000);
    buf_t gz = gzip_of(page.p, page.len);
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    http_req_t *r = start(false, 0);
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, gz.p, gz.len));
    CHECK(!http_decoded(r));
    CHECK(strstr(asked[0], "\r\nAccept-Encoding: identity\r\n") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);      // no decoder was ever taken
    http_close(r);
    free(got.p);
    free(page.p);
    free(gz.p);
}

TEST(an_answer_that_is_not_gzip_is_read_as_it_comes) {
    buf_t page = text(5000);
    static const char *const heads[] = {OK_PLAIN, OK_PLAIN "Content-Encoding: br\r\n",
                                        OK_PLAIN "Content-Encoding: gzip, gzip\r\n"};
    for (size_t i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        script_reset();
        answer(heads[i], page.p, page.len, i ? 100 : 0);
        http_req_t *r = start(true, 0);
        CHECK(heap_tag_used(HEAP_ZLIB) > 0);    // in hand while the answer is awaited
        http_state_t end;
        buf_t got = read_all(r, 512, 1, &end);
        CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);  // given back as soon as the headers said so
        free(got.p);
        http_close(r);
        script_reset();
        answer(heads[i], page.p, page.len, i ? 100 : 0);
        r = start(true, 0);
        got = read_all(r, 512, SIZE_MAX, &end);
        CHECK(end == HTTP_DONE && same(got, page.p, page.len));
        CHECK(!http_decoded(r));
        http_close(r);
        free(got.p);
    }
    free(page.p);
}

TEST(gzip_is_named_in_either_case_and_by_its_old_name) {
    buf_t page = text(3000);
    buf_t gz = gzip_of(page.p, page.len);
    static const char *const heads[] = {OK_PLAIN "content-encoding: GZIP\r\n",
                                        OK_PLAIN "Content-Encoding: x-gzip\r\n"};
    for (size_t i = 0; i < 2; i++) {
        script_reset();
        answer(heads[i], gz.p, gz.len, 0);
        http_req_t *r = start(true, 0);
        http_state_t end;
        buf_t got = read_all(r, 512, SIZE_MAX, &end);
        CHECK(end == HTTP_DONE && same(got, page.p, page.len) && http_decoded(r));
        http_close(r);
        free(got.p);
    }
    free(page.p);
    free(gz.p);
}

// Without the room for a decoder (the reserve and a handshake's room left free), the request
// doesn't ask, so the answer comes plain: nothing can fail for memory later.
TEST(without_memory_for_a_decoder_the_request_does_not_ask) {
    buf_t page = text(3000);
    size_t need = gz_heap_sram() + heap_reserve() + TLS_HEAP_NEEDED;
    script_reset();
    answer(OK_PLAIN, page.p, page.len, 0);
    heap_free_now = need - 1;
    http_req_t *r = start(true, 0);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len) && !http_decoded(r));
    CHECK(strstr(asked[0], "\r\nAccept-Encoding: identity\r\n") != NULL);
    http_close(r);
    free(got.p);

    script_reset();
    answer(OK_PLAIN, page.p, page.len, 0);
    heap_free_now = need;
    r = start(true, 0);
    CHECK(heap_tag_used(HEAP_ZLIB) > 0);
    got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(strstr(asked[0], "\r\nAccept-Encoding: gzip\r\n") != NULL);
    http_close(r);
    free(got.p);

    // ...and that room in one piece: a connection's large blocks need it (tls_admit.h)
    script_reset();
    answer(OK_PLAIN, page.p, page.len, 0);
    heap_largest_now = TLS_HEAP_NEEDED + TLS_SETUP_MARGIN - 1;
    r = start(true, 0);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len) && !http_decoded(r));
    CHECK(strstr(asked[0], "\r\nAccept-Encoding: identity\r\n") != NULL);
    http_close(r);
    free(got.p);
    free(page.p);
}

// #1146's answers: a header line of several KB fills the headers kept, and the Content-Encoding
// line after it isn't among them. The body is decoded all the same.
TEST(the_encoding_is_known_when_its_line_was_not_kept) {
    buf_t page = text(3000);
    buf_t gz = gzip_of(page.p, page.len);
    buf_t head = {0};
    static const char first[] = "HTTP/1.1 200 OK\r\nContent-Security-Policy: ";
    static const char then[] = "\r\nContent-Encoding: gzip\r\n";
    put(&head, first, strlen(first));
    for (int i = 0; i < 4060; i++)              // kept, and leaves no room for the next line
        put(&head, "p", 1);
    put(&head, then, sizeof(then));             // with its NUL: answer() takes a string
    script_reset();
    answer((const char *)head.p, gz.p, gz.len, 0);
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len) && http_decoded(r));
    CHECK(!http_resp_has_header(http_response(r), "content-encoding"));
    http_close(r);
    free(got.p);
    free(head.p);
    free(page.p);
    free(gz.p);
}

TEST(a_body_that_the_close_ends) {
    buf_t page = text(9000);
    buf_t gz = gzip_of(page.p, page.len);
    script_reset();
    answer_to_close(OK_GZIP, gz.p, gz.len, false);
    piece = 100;
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len) && http_decoded(r));
    http_close(r);
    free(got.p);

    script_reset();                             // closed properly, halfway through the data
    answer_to_close(OK_GZIP, gz.p, gz.len / 2, false);
    expect_damaged("half the data, then the close", "the compressed answer is damaged: ");
    free(page.p);
    free(gz.p);
}

TEST(two_gzip_members_are_one_body) {
    buf_t page = text(6000);
    buf_t a = gzip_of(page.p, 2500), b = gzip_of(page.p + 2500, 3500);
    put(&a, b.p, b.len);
    script_reset();
    answer(OK_GZIP, a.p, a.len, 0);
    piece = 13;
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 300, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len));
    http_close(r);
    free(got.p);
    free(a.p);
    free(b.p);
    free(page.p);
}

TEST(an_answer_without_a_body_takes_no_decoder_along) {
    script_reset();
    method = "HEAD";
    answers[n_answers++] = (answer_t){(uint8_t *)strdup(OK_GZIP "Content-Length: 500\r\n\r\n"),
                                      strlen(OK_GZIP "Content-Length: 500\r\n\r\n"), false, false};
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 64, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && got.len == 0 && !http_decoded(r));
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    http_close(r);
    free(got.p);

    script_reset();
    answer("HTTP/1.1 304 Not Modified\r\nContent-Encoding: gzip\r\n", (const uint8_t *)"", 0, 0);
    r = start(true, 0);
    got = read_all(r, 64, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && got.len == 0 && !http_decoded(r));
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    http_close(r);
    free(got.p);
}

// Compressed bytes that make no data (zeros after the end, which gzip allows as padding) are
// no progress: the floor ends the request, as it ends a body that trickles.
TEST(padding_without_end_is_a_server_too_slow) {
    buf_t page = text(2000);
    buf_t gz = gzip_of(page.p, page.len);
    size_t zeros = 64 * 1024;
    uint8_t *body = calloc(1, gz.len + zeros);
    memcpy(body, gz.p, gz.len);
    script_reset();
    answer(OK_GZIP, body, gz.len + zeros, 0);
    piece = 8;
    idle_step_us = 500000;
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    if (end != HTTP_FAILED)
        printf("  %zu bytes, state %d, \"%s\"\n", got.len, (int)end, http_error(r));
    CHECK(end == HTTP_FAILED && strstr(http_error(r), "the server is too slow") != NULL);
    if (unz_late_stuck)                 // a wait for it takes half a second here, too
        CHECK(got.len <= page.len && same(got, page.p, got.len));
    else
        CHECK(same(got, page.p, page.len));
    http_close(r);
    free(got.p);
    free(body);
    free(page.p);
    free(gz.p);
}

// Data in hand for a caller that is slow to take it isn't the server's lateness: the timeout
// between pieces doesn't run on it.
TEST(a_slow_caller_does_not_time_out_on_data_in_hand) {
    buf_t page = text(50000);
    buf_t gz = gzip_of(page.p, page.len);
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    piece = 4096;
    http_req_t *r = start(true, 0);
    buf_t got = {0};
    uint8_t one[256];
    bool failed = false;
    for (int i = 0; i < 100000 && !failed; i++) {
        int n = http_read(r, one, sizeof(one));
        if (n < 0)
            break;
        put(&got, one, (size_t)n);
        // The caller, busy elsewhere: 2 s a read. ("Not yet" takes the stand-in a moment only.)
        now_us += n || !unz_late_stuck ? 2 * 1000000 : 1000;
        failed = http_poll(r) == HTTP_FAILED;
    }
    if (failed)
        printf("  after %zu bytes: %s\n", got.len, http_error(r));
    CHECK(!failed && http_poll(r) == HTTP_DONE && same(got, page.p, page.len));
    http_close(r);
    free(got.p);

    // one read, then well past the timeout with decoded data still in hand: not the server's
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    piece = 4096;
    r = start(true, 0);
    int n = 0;
    for (int i = 0; i < 100 && n == 0; i++)
        n = http_read(r, one, sizeof(one));
    CHECK_EQ(n, (int)sizeof(one));
    now_us += 40 * 1000000;
    CHECK(http_poll(r) == HTTP_BODY);
    http_state_t end;
    got = read_all(r, 512, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && got.len == page.len - sizeof(one));
    http_close(r);
    free(got.p);

    // ...but a server that stops halfway, nothing in hand, is timed out as ever
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    answers[0].len -= gz.len / 2;
    answers[0].stall = true;
    idle_step_us = 1000000;
    r = start(true, 0);
    got = read_all(r, 512, SIZE_MAX, &end);
    if (end != HTTP_FAILED)
        printf("  %zu bytes, state %d\n", got.len, (int)end);
    CHECK(end == HTTP_FAILED && (!strcmp(http_error(r), "timed out reading the body") ||
                                 (unz_late_stuck && strstr(http_error(r), "the server is too slow"))));
    http_close(r);
    free(got.p);
    free(page.p);
    free(gz.p);
}

// A decoder that is slow isn't the server's lateness either: the time it takes counts for no timeout but
// the floor's, and the server has the whole of its own again afterwards.
TEST(a_slow_decoder_is_not_the_server) {
    if (!unz_late_stuck)
        return;                                 // only the stand-in is ever slow
    buf_t page = text(50000);
    buf_t gz = gzip_of(page.p, page.len);
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    size_t whole = answers[0].len;
    answers[0].len -= gz.len - 5;               // of the body so far: too little to give data
    answers[0].stall = true;
    http_req_t *r = start(true, 0);
    uint8_t one[256];
    for (int i = 0; i < 100 && http_poll(r) != HTTP_BODY; i++)
        ;
    unz_late_stuck(40);
    for (int i = 0; i < 50; i++) {              // past the 30 s of silence a server may have
        CHECK_EQ(http_read(r, one, sizeof(one)), 0);
        now_us += 1000000;
    }
    answers[0].len = whole;
    answers[0].stall = false;
    http_state_t end;
    buf_t got = read_all(r, 512, SIZE_MAX, &end);
    if (end != HTTP_DONE)
        printf("  %s\n", http_error(r));
    CHECK(end == HTTP_DONE && same(got, page.p, page.len));
    http_close(r);
    free(got.p);
    free(page.p);
    free(gz.p);
}

static void expect_damaged(const char *what, const char *why) {
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 700, SIZE_MAX, &end);
    if (end != HTTP_FAILED || !strstr(http_error(r), why))
        printf("  %s: %s, \"%s\"\n", what, end == HTTP_DONE ? "done" : "not done", http_error(r));
    CHECK(end == HTTP_FAILED && strstr(http_error(r), why) != NULL);
    http_close(r);
    free(got.p);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
}

TEST(damage_and_a_cut_fail_the_request) {
    buf_t page = text(40000);
    buf_t gz = gzip_of(page.p, page.len);
    uint8_t *bad = malloc(gz.len + 16);

    script_reset();                             // a byte changed in the middle
    memcpy(bad, gz.p, gz.len);
    bad[gz.len / 2] ^= 0x55;
    answer(OK_GZIP, bad, gz.len, 0);
    expect_damaged("a changed byte", "the compressed answer is damaged: ");

    script_reset();                             // the checksum at the end
    memcpy(bad, gz.p, gz.len);
    bad[gz.len - 6] ^= 1;
    answer(OK_GZIP, bad, gz.len, 100);
    expect_damaged("a wrong checksum", "the compressed answer is damaged: ");

    script_reset();                             // the same: what came before the failure is the page,
    answer(OK_GZIP, bad, gz.len, 100);          // all of it and unchanged (the checksum is the last word)
    {
        http_req_t *r = start(true, 0);
        http_state_t end;
        buf_t got = read_all(r, 65536, SIZE_MAX, &end);
        CHECK(end == HTTP_FAILED && strstr(http_error(r), "the compressed answer is damaged: ") != NULL);
        CHECK(same(got, page.p, page.len));
        http_close(r);
        free(got.p);
        CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
        CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
    }

    script_reset();                             // half of it, as a whole body
    answer(OK_GZIP, gz.p, gz.len / 2, 0);
    expect_damaged("half the data", "the compressed answer is damaged: ");

    script_reset();                             // something after the end
    memcpy(bad, gz.p, gz.len);
    memcpy(bad + gz.len, "trailing", 8);
    answer(OK_GZIP, bad, gz.len + 8, 0);
    expect_damaged("data after the end", "the compressed answer is damaged: ");

    script_reset();                             // not gzip at all
    answer(OK_GZIP, page.p, 2000, 0);
    expect_damaged("plain text", "the compressed answer is damaged: not in gzip format");

    script_reset();                             // the connection lost before the body's length
    answer(OK_GZIP, gz.p, gz.len, 0);
    answers[0].len -= gz.len / 2;
    answers[0].reset = true;
    expect_damaged("a lost connection", "");
    free(bad);
    free(page.p);
    free(gz.p);
}

TEST(an_empty_body_needs_no_gzip_data) {
    script_reset();
    answer(OK_GZIP, (const uint8_t *)"", 0, 0);
    http_req_t *r = start(true, 0);
    http_state_t end;
    buf_t got = read_all(r, 64, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && got.len == 0);
    http_close(r);
    free(got.p);

    script_reset();                             // the same in chunks: there is a body, of nothing
    answer(OK_GZIP, (const uint8_t *)"", 0, 5);
    r = start(true, 0);
    got = read_all(r, 64, SIZE_MAX, &end);
    if (end != HTTP_DONE)
        printf("  %s\n", http_error(r));
    CHECK(end == HTTP_DONE && got.len == 0);
    http_close(r);
    free(got.p);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
}

TEST(a_redirect_leads_to_a_gzip_answer) {
    buf_t page = text(9000);
    buf_t gz = gzip_of(page.p, page.len);
    script_reset();
    // the redirect's own body says it is gzip and isn't: it is never read
    answer("HTTP/1.1 302 Found\r\nLocation: https://other.example/x\r\nContent-Encoding: gzip\r\n",
           (const uint8_t *)"moved", 5, 0);
    answer(OK_GZIP, gz.p, gz.len, 300);
    http_req_t *r = start(true, 3);
    http_state_t end;
    buf_t got = read_all(r, 1000, SIZE_MAX, &end);
    CHECK(end == HTTP_DONE && same(got, page.p, page.len) && http_decoded(r));
    CHECK_EQ(opened, 2u);
    CHECK(strstr(asked[0], "Accept-Encoding: gzip") && strstr(asked[1], "Accept-Encoding: gzip"));
    http_close(r);
    free(got.p);
    free(page.p);
    free(gz.p);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
}

// 8 MB of zeros in a few KB: only what the caller reads is ever made.
TEST(a_small_answer_that_inflates_to_megabytes_makes_what_is_read) {
    size_t big = 8u << 20;
    uint8_t *zeros = calloc(1, big);
    buf_t gz = gzip_of(zeros, big);
    CHECK(gz.len < 16384);
    script_reset();
    answer(OK_GZIP, gz.p, gz.len, 0);
    http_req_t *r = start(true, 0);
    size_t before = heap_tag_used(HEAP_ZLIB) + heap_tag_used(HEAP_HTTP);
    CHECK(heap_tag_used(HEAP_ZLIB) <= GZ_HEAP);
    http_state_t end;
    buf_t got = read_all(r, 4096, 65536, &end);
    CHECK(end == HTTP_BODY && got.len >= 65536 && got.len < 65536 + 4096);
    CHECK(heap_tag_used(HEAP_ZLIB) + heap_tag_used(HEAP_HTTP) <= before);
    http_close(r);
    free(got.p);
    free(zeros);
    free(gz.p);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
}

TEST_MAIN(
    RUN(a_gzip_answer_comes_out_as_its_data_whatever_the_pieces);
    RUN(a_caller_that_does_not_ask_gets_what_the_server_sent);
    RUN(an_answer_that_is_not_gzip_is_read_as_it_comes);
    RUN(gzip_is_named_in_either_case_and_by_its_old_name);
    RUN(without_memory_for_a_decoder_the_request_does_not_ask);
    RUN(the_encoding_is_known_when_its_line_was_not_kept);
    RUN(a_body_that_the_close_ends);
    RUN(two_gzip_members_are_one_body);
    RUN(an_answer_without_a_body_takes_no_decoder_along);
    RUN(padding_without_end_is_a_server_too_slow);
    RUN(a_slow_caller_does_not_time_out_on_data_in_hand);
    RUN(a_slow_decoder_is_not_the_server);
    RUN(damage_and_a_cut_fail_the_request);
    RUN(an_empty_body_needs_no_gzip_data);
    RUN(a_redirect_leads_to_a_gzip_answer);
    RUN(a_small_answer_that_inflates_to_megabytes_makes_what_is_read);
    script_reset();
)
