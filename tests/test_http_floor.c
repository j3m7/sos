// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// http_read()'s progress floor (src/net/http.c): a body that trickles in is given up however its
// bytes are spaced, and the caller's own pauses aren't held against the server. The connection
// is a fake; the clock is the test's.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/log.h"
#include "net/http.h"
#include "pico/time.h"
#include "time/tzshow.h"
#include "tls/tls.h"

#include "test.h"

static uint64_t now_us;
uint64_t time_us_64(void) { return now_us; }

static const char head[] = "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n";
static size_t head_sent, waiting;               // body bytes there to read
struct tls_conn { int unused; };
static struct tls_conn conn;
static tls_stats_t stats;

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms,
                        tls_use_t use) {
    (void)host; (void)port; (void)o; (void)timeout_ms; (void)use;
    head_sent = waiting = 0;
    return &conn;
}
tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o,
                           uint32_t timeout_ms, tls_use_t use) {
    return tls_open_ex(host, port, o, timeout_ms, use);
}
bool tls_is_plain(const tls_conn_t *c) { (void)c; return false; }
tls_state_t tls_poll(tls_conn_t *c) { (void)c; return TLS_READY; }
int tls_write(tls_conn_t *c, const void *buf, size_t len) { (void)c; (void)buf; return (int)len; }
const char *tls_error(const tls_conn_t *c) { (void)c; return ""; }
void tls_close(tls_conn_t *c) { (void)c; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { (void)c; return &stats; }
int tls_read(tls_conn_t *c, void *buf, size_t len) {
    (void)c;
    if (head_sent < sizeof(head) - 1) {
        size_t n = sizeof(head) - 1 - head_sent;
        n = n < len ? n : len;
        memcpy(buf, head + head_sent, n);
        head_sent += n;
        return (int)n;
    }
    size_t n = waiting < len ? waiting : len;
    memset(buf, 'x', n);
    waiting -= n;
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
static unsigned logged;
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; logged++; }
static unsigned quota = UINT32_MAX;         // so many lines may still go into the log
bool log_quota_take(log_quota_t *q, unsigned per_sec) {
    CHECK_EQ(per_sec, 10);
    if (quota)
        return quota--;
    q->dropped++;
    return false;
}
unsigned log_quota_dropped(log_quota_t *q) { unsigned n = q->dropped; q->dropped = 0; return n; }
void tzshow(int64_t t, int form, char *buf, unsigned len) { (void)t; (void)form; snprintf(buf, len, "-"); }

static http_req_t *open_body(void) {
    now_us = 1000000;
    const char *err = NULL;
    http_opts_t o = {.method = "GET", .url = "https://www.example/"};
    http_req_t *r = http_start(&o, &err);
    CHECK(r != NULL);
    for (int i = 0; r && i < 100 && http_poll(r) != HTTP_BODY; i++)
        now_us += 1000;
    CHECK(r && http_poll(r) == HTTP_BODY);
    return r;
}

// A caller that reads until there is nothing and then waits for the next byte, 1.001 s at most
// (as the `http` command does), with `bytes` every `gap_us`. Seconds until it failed; 0 if it
// hasn't in an hour.
static unsigned trickled(uint64_t gap_us, size_t bytes) {
    http_req_t *r = open_body();
    uint8_t buf[64];
    uint64_t t0 = now_us, next = now_us + gap_us;
    unsigned secs = 0;
    while (now_us - t0 < 3600ull * 1000000) {
        int n;
        while ((n = http_read(r, buf, sizeof(buf))) > 0)
            ;
        if (n < 0) {
            CHECK(!strcmp(http_error(r), "the server is too slow: under 4 KB in 60 s"));
            secs = (unsigned)((now_us - t0) / 1000000);
            break;
        }
        uint64_t wake = now_us + 1001000;
        now_us = wake < next ? wake : next;
        if (now_us >= next) {
            waiting += bytes;
            next += gap_us;
        }
    }
    http_close(r);
    return secs;
}

TEST(a_trickle_is_given_up_however_its_bytes_are_spaced) {
    static const uint64_t gaps[] = {500000, 1000000, 1001000, 1500000, 2000000, 10000000, 29000000};
    for (size_t i = 0; i < sizeof(gaps) / sizeof(gaps[0]); i++) {
        unsigned secs = trickled(gaps[i], 1);
        if (secs < 60 || secs > 62)
            printf("  a byte every %u ms: %u s\n", (unsigned)(gaps[i] / 1000), secs);
        CHECK(secs >= 60 && secs <= 62);
    }
}

// Slow, with seconds between its pieces, but over the floor (by enough that a window which misses
// one piece still has its 4 KB): left alone. Under it: not.
TEST(a_slow_server_above_the_floor_gets_through) {
    static const unsigned gaps_s[] = {2, 5, 10, 20};
    for (size_t i = 0; i < sizeof(gaps_s) / sizeof(gaps_s[0]); i++) {
        size_t enough = 4096 * gaps_s[i] / 60;
        CHECK_EQ(trickled(gaps_s[i] * 1000000ull, enough * 2), 0u);
        unsigned secs = trickled(gaps_s[i] * 1000000ull, enough * 3 / 4);
        CHECK(secs >= 60 && secs <= 62);
    }
}

TEST(the_callers_pauses_are_not_the_servers) {
    http_req_t *r = open_body();
    uint8_t buf[64];
    for (int i = 0; i < 10; i++) {              // a page shown, then 20 s of reading it
        waiting = sizeof(buf);
        CHECK_EQ(http_read(r, buf, sizeof(buf)), (int)sizeof(buf));
        now_us += 20000000;
    }
    CHECK_EQ(http_read(r, buf, sizeof(buf)), 0);
    now_us += 20000000;                         // a pause that began after an empty read
    waiting = sizeof(buf);
    CHECK_EQ(http_read(r, buf, sizeof(buf)), (int)sizeof(buf));
    CHECK(http_poll(r) == HTTP_BODY);
    http_close(r);
}

// Held up past the 30 s idle timeout (a job stopped, a full channel), with the answer there or
// on its way: the request goes on. A server that then says nothing still times out.
TEST(a_long_pause_of_the_callers_is_no_timeout) {
    uint8_t buf[64];
    for (int here = 0; here < 2; here++) {
        http_req_t *r = open_body();
        waiting = here ? sizeof(buf) : 0;
        now_us += 100 * 1000000ull;
        CHECK_EQ(http_poll(r), HTTP_BODY);      // the caller polls before it reads
        CHECK_EQ(http_read(r, buf, sizeof(buf)), here ? (int)sizeof(buf) : 0);
        now_us += 1000000;
        waiting = sizeof(buf);
        CHECK_EQ(http_read(r, buf, sizeof(buf)), (int)sizeof(buf));
        uint64_t t0 = now_us;
        int n = 0;
        while (n >= 0 && now_us - t0 < 3600ull * 1000000) {
            now_us += 1000000;
            n = http_poll(r) == HTTP_FAILED ? -1 : http_read(r, buf, sizeof(buf));
        }
        CHECK_EQ(now_us - t0, 31 * 1000000ull);
        CHECK(!strcmp(http_error(r), "timed out reading the body"));
        http_close(r);
    }
}

// Requests in a loop, each with its line: no more than the log takes, and how many were left out.
TEST(the_log_has_a_limit) {
    logged = 0;
    quota = 3;
    for (int i = 0; i < 8; i++)
        trickled(1000000, 1);
    CHECK_EQ(logged, 3);
    quota = UINT32_MAX;
    trickled(1000000, 1);
    CHECK_EQ(logged, 5);
}

TEST_MAIN(
    RUN(the_log_has_a_limit);
    RUN(a_trickle_is_given_up_however_its_bytes_are_spaced);
    RUN(a_slow_server_above_the_floor_gets_through);
    RUN(the_callers_pauses_are_not_the_servers);
    RUN(a_long_pause_of_the_callers_is_no_timeout);
)
