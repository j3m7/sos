// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/http_req.c: the head of a request to the web server.

#include <stdint.h>
#include <string.h>

#include "httpd/http_req.h"
#include "test.h"

static http_req_t r;

// Feed n bytes in pieces of `piece`; returns how many were used.
static size_t feed(const char *s, size_t n, size_t piece) {
    http_req_init(&r);
    size_t used = 0;
    while (used < n && r.state == HTTP_REQ_MORE) {
        size_t k = n - used < piece ? n - used : piece;
        used += http_req_feed(&r, (const uint8_t *)s + used, k);
    }
    return used;
}

// The status a head gets (200: accepted, 0: not complete), the same whole and byte by byte.
static int status_n(const char *s, size_t n) {
    feed(s, n, 1);
    int one = r.state == HTTP_REQ_DONE ? 200 : r.state == HTTP_REQ_MORE ? 0 : r.status;
    feed(s, n, n);
    int all = r.state == HTTP_REQ_DONE ? 200 : r.state == HTTP_REQ_MORE ? 0 : r.status;
    CHECK_EQ(one, all);
    return all;
}

static int status(const char *s) {
    return status_n(s, strlen(s));
}

// The same for a request line and headers that would be complete but for their Host.
static int with_host(const char *line, const char *headers) {
    char s[512];
    snprintf(s, sizeof(s), "%s HTTP/1.1\r\nHost: sos\r\n%s\r\n", line, headers);
    return status(s);
}

TEST(a_browsers_get) {
    CHECK_EQ(status("GET /~alice/?f=vlm.json HTTP/1.1\r\nHost: sos\r\nUser-Agent: X/1 (a; b)\r\n"
                    "Accept: */*\r\nAccept-Encoding: gzip, deflate\r\nConnection: keep-alive\r\n\r\n"), 200);
    CHECK(!strcmp(r.target, "/~alice/?f=vlm.json"));
    CHECK(!r.head);
}

TEST(head_and_versions) {
    CHECK_EQ(status("HEAD / HTTP/1.0\r\n\r\n"), 200);
    CHECK(r.head);
    CHECK(!strcmp(r.target, "/"));
    CHECK_EQ(status("GET / HTTP/1.0\n\n"), 200);        // bare LF, as the client takes it
    CHECK_EQ(status("GET / HTTP/1.2\r\n\r\n"), 505);
    CHECK_EQ(status("GET / HTTP/2.0\r\n\r\n"), 505);
    CHECK_EQ(status("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"), 505);
    CHECK_EQ(status("GET /\r\n\r\n"), 400);             // HTTP/0.9
    CHECK_EQ(status("GET / HTTP/1.1x\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/11\r\n\r\n"), 400);
    CHECK_EQ(status("GET / http/1.1\r\n\r\n"), 400);
}

TEST(other_methods) {
    CHECK_EQ(status("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello"), 405);
    CHECK_EQ(status("OPTIONS * HTTP/1.1\r\n\r\n"), 405);
    CHECK_EQ(status("get / HTTP/1.1\r\n\r\n"), 405);    // methods are case-sensitive
    CHECK_EQ(status("GETS / HTTP/1.1\r\n\r\n"), 405);
    CHECK_EQ(status("HEAD / HTTP/3.0\r\n\r\n"), 505);
    CHECK(r.head);                                      // so the refusal has no body
}

TEST(bad_request_lines) {
    CHECK_EQ(status(" GET / HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET  / HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET /  HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1 \r\n\r\n"), 400);
    CHECK_EQ(status("GET\t/ HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET /a b HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET /\x7f HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET /caf\xc3\xa9 HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("GET /\rX HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("G(T / HTTP/1.1\r\n\r\n"), 400);
    static const char nul[] = "GET /a\0b HTTP/1.1\r\n\r\n";
    CHECK_EQ(status_n(nul, sizeof(nul) - 1), 400);
    static const char nul_end[] = "GET / HTTP/1.1\0junk\r\n\r\n";
    CHECK_EQ(status_n(nul_end, sizeof(nul_end) - 1), 400);
    CHECK_EQ(status("\x16\x03\x01\x02\n"), 400);        // a TLS hello, at its first LF
}

// A refused HEAD is known as one, so that its answer has no body.
TEST(refused_heads) {
    static char s[HTTP_REQ_HEAD_MAX + 64];
    CHECK_EQ(status("HEAD /a b HTTP/1.1\r\n\r\n"), 400);
    CHECK(r.head);
    CHECK_EQ(status("\r\nHEAD / HTTP/1.1\r\nbad\r\n\r\n"), 400);
    CHECK(r.head);
    int n = snprintf(s, sizeof(s), "HEAD /");
    memset(s + n, 'x', sizeof(s) - (size_t)n);
    CHECK_EQ(status_n(s, sizeof(s)), 414);
    CHECK(r.head);
    CHECK_EQ(status("HEADS / HTTP/1.1\r\n\r\n"), 405);
    CHECK(!r.head);
    CHECK_EQ(status("GET /a b HTTP/1.1\r\n\r\n"), 400);
    CHECK(!r.head);
}

TEST(blank_lines_first) {
    CHECK_EQ(status("\r\nGET / HTTP/1.0\r\n\r\n"), 200);
    CHECK_EQ(status("\r\n\r\nGET / HTTP/1.0\r\n\r\n"), 200);
    CHECK_EQ(status("\n\n\n\nGET / HTTP/1.0\r\n\r\n"), 200);
    CHECK_EQ(status("\n\n\n\n\nGET / HTTP/1.1\r\n\r\n"), 400);
    CHECK_EQ(status("\r\n\r\n\r\n"), 400);
}

TEST(bad_headers) {
    CHECK_EQ(status("GET / HTTP/1.1\r\nHost\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1\r\nHost : a\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1\r\n: a\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1\r\nA: b\r\n folded\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1\r\nA: b\rC: d\r\n\r\n"), 400);
    CHECK_EQ(status("GET / HTTP/1.1\r\nA: \x01\r\n\r\n"), 400);
    static const char nul[] = "GET / HTTP/1.1\r\nContent-Length: 0\0" "5\r\n\r\n";
    CHECK_EQ(status_n(nul, sizeof(nul) - 1), 400);
    CHECK_EQ(with_host("GET /", "A:\r\nB:\tx\ty \r\nC: caf\xc3\xa9\r\n"), 200);
}

TEST(no_bodies) {
    CHECK_EQ(with_host("GET /", "Content-Length: 0\r\n"), 200);
    CHECK_EQ(with_host("GET /", "content-length:00 \r\n"), 200);
    CHECK_EQ(with_host("GET /", "Content-Length: 5\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Content-Length: 05\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Content-Length: 0, 0\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Content-Length: -1\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Content-Length:\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Content-Length: 0\r\nContent-Length: 9\r\n"), 400);
    CHECK_EQ(with_host("GET /", "TRANSFER-ENCODING: chunked\r\n"), 400);
}

TEST(the_host) {
    CHECK_EQ(status("GET / HTTP/1.1\r\n\r\n"), 400);           // required
    CHECK_EQ(status("GET / HTTP/1.0\r\n\r\n"), 200);
    CHECK(!strcmp(r.host, ""));
    CHECK_EQ(status("GET / HTTP/1.1\r\nhOST:\t sos.local:80 \t\r\nA: b\r\n\r\n"), 200);
    CHECK(!strcmp(r.host, "sos.local:80"));
    CHECK(!strcmp(r.target, "/"));
    CHECK_EQ(status("GET / HTTP/1.1\r\nHost:\r\n\r\n"), 400);
    CHECK_EQ(with_host("GET /", "Host: sos\r\n"), 400);         // twice, even the same
    CHECK_EQ(with_host("GET /", "Host: evil.example\r\n"), 400);
}

TEST(what_follows_is_left) {
    static const char two[] = "GET /a HTTP/1.0\r\n\r\nGET /b HTTP/1.0\r\n\r\n";
    CHECK_EQ(feed(two, sizeof(two) - 1, sizeof(two) - 1), strlen("GET /a HTTP/1.0\r\n\r\n"));
    CHECK_EQ(r.state, HTTP_REQ_DONE);
    CHECK(!strcmp(r.target, "/a"));
    CHECK_EQ(http_req_feed(&r, (const uint8_t *)"x", 1), 0);
    CHECK_EQ(status("GET / HTTP/1.1\r\nA: b\r\n"), 0);  // not complete
}

TEST(accept_encoding) {
    static const char *const yes[] = {
        "gzip", "GZIP", "x-gzip", "deflate, gzip;q=1.0, *;q=0.5", "br,gzip", "gzip ; q=0.001",
        "gzip;Q=1", "gzip\t", "identity;q=0, gzip;q=0.5 , br", ", ,gzip",
    };
    static const char *const no[] = {
        "", "*", "br", "gzipx", "xgzip", "gzip;q=0", "gzip;q=0.000", "gzip; q=0.0, br", "gzip;q=",
        "gzip;q=x", "gzip;q=1x", "gzip;v=1", "gzip br", "gzip/1", "br;gzip", "\"gzip\"",
    };
    char h[120];
    for (size_t i = 0; i < sizeof(yes) / sizeof(*yes); i++) {
        snprintf(h, sizeof(h), "Accept-Encoding: %s\r\n", yes[i]);
        CHECK_EQ(with_host("GET /", h), 200);
        if (!r.gzip)
            fprintf(stderr, "not taken: %s\n", yes[i]);
        CHECK(r.gzip);
    }
    for (size_t i = 0; i < sizeof(no) / sizeof(*no); i++) {
        snprintf(h, sizeof(h), "Accept-Encoding: %s\r\n", no[i]);
        CHECK_EQ(with_host("GET /", h), 200);
        if (r.gzip)
            fprintf(stderr, "taken: %s\n", no[i]);
        CHECK(!r.gzip);
    }
    CHECK_EQ(with_host("GET /", "Accept-Encoding: br\r\naccept-encoding: gzip\r\n"), 200);
    CHECK(r.gzip);                                      // two of them are one list
    CHECK_EQ(with_host("GET /", "X-Accept-Encoding: gzip\r\n"), 200);
    CHECK(!r.gzip);
}

TEST(limits) {
    static char s[HTTP_REQ_HEAD_MAX + 64];
    // A head of exactly the limit is taken; one byte more isn't.
    for (int over = 0; over < 2; over++) {
        int n = snprintf(s, sizeof(s), "GET / HTTP/1.0\r\nA: ");
        memset(s + n, 'x', sizeof(s) - (size_t)n);
        size_t end = HTTP_REQ_HEAD_MAX - 4 + (size_t)over;
        memcpy(s + end, "\r\n\r\n", 4);
        CHECK_EQ(status_n(s, end + 4), over ? 431 : 200);
    }
    // Empty lines before it don't count towards it.
    int b = snprintf(s, sizeof(s), "\r\n\r\nGET / HTTP/1.0\r\nA: ");
    memset(s + b, 'x', sizeof(s) - (size_t)b);
    memcpy(s + HTTP_REQ_HEAD_MAX, "\r\n\r\n", 4);
    CHECK_EQ(status_n(s, HTTP_REQ_HEAD_MAX + 4), 200);
    // A request line that never ends is the target's fault.
    int n = snprintf(s, sizeof(s), "GET /");
    memset(s + n, 'x', sizeof(s) - (size_t)n);
    CHECK_EQ(status_n(s, sizeof(s)), 414);
}

TEST_MAIN(
    RUN(a_browsers_get);
    RUN(head_and_versions);
    RUN(other_methods);
    RUN(bad_request_lines);
    RUN(refused_heads);
    RUN(blank_lines_first);
    RUN(bad_headers);
    RUN(no_bodies);
    RUN(the_host);
    RUN(what_follows_is_left);
    RUN(limits);
    RUN(accept_encoding);
)
