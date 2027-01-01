// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/http.h"
#include "net/progress.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#if SOS_HAVE_FILES
#include "files/unz.h"
#define HTTP_CAN_GZIP 1
#else
#define HTTP_CAN_GZIP 0
// zlib comes with the card's commands (CMakeLists.txt): a build without them has no decoder,
// so a request never asks for gzip there (take_decoder()). These keep the rest as it is.
typedef enum { UNZ_OK, UNZ_WAIT, UNZ_FAILED } unz_result_t;
typedef struct {
    const char *error;
    uint64_t in_total, out_total;
} unz_t;
static inline bool unz_init(unz_t *u) { (void)u; return false; }
static inline bool unz_reset(unz_t *u) { (void)u; return false; }
static inline void unz_end(unz_t *u) { (void)u; }
static inline bool unz_pending(const unz_t *u) { (void)u; return false; }
static inline bool unz_finish(unz_t *u) { (void)u; return false; }
static inline size_t unz_heap_sram(void) { return 0; }
static inline unz_result_t unz_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out,
                                    size_t cap, size_t *made) {
    (void)u; (void)in; (void)in_len; (void)out; (void)cap;
    *made = 0;
    return UNZ_FAILED;
}
#endif
#include "shell/termtext.h"
#include "time/tzshow.h"

#define RX_SIZE 1024            // decrypted bytes waiting for the parser

struct http_req {
    http_state_t state;
    char method[16];
    http_url_t url;
    char url_text[HTTP_URL_MAX + 1];    // url as text (http_url())
    uint8_t max_redirects, redirects;
    bool allow_plain, allow_downgrade;
    uint32_t timeout_ms;
    uint32_t rx_window;                 // http_opts_t's: each connection's (redirects too)
    tls_conn_t *tls;
    tls_use_t use;

    char *out;                  // request headers and body; freed once sent
    size_t out_len, out_sent;

    http_resp_t resp;
    uint8_t rx[RX_SIZE];
    size_t rx_pos, rx_len;

    // A compressed answer (http_opts_t.gzip, docs/design/http-gzip.md).
    bool want_gzip;
    unz_t *unz;                         // a decoder in hand: the request asked for gzip
    bool decoding;                      // the answer is gzip: http_read() gives what it makes
    bool raw_done;                      // decoding: the body off the connection has ended
    const uint8_t *gz_in;               // body bytes, in rx, that unz hasn't taken yet
    size_t gz_in_len;

    uint64_t start_us, deadline_us, headers_us, end_us;
    progress_t body_progress;           // the body's floor (#532): idle alone lets a drip go on
    uint64_t last_read_us;              // the caller's last http_read(), to tell its pauses
    bool starved;                       // ...which had nothing to give: the caller waits for us
    char error[HTTP_ERROR_MAX];
};

// What became of a request, in the log: ten lines a second for all of them, since whoever may start one can start
// them in a loop.
#define LOG_PER_SEC 10

static void __attribute__((format(printf, 2, 3))) say(int level, const char *fmt, ...) {
    static log_quota_t quota;
    if (!log_quota_take(&quota, LOG_PER_SEC))
        return;
    unsigned dropped = log_quota_dropped(&quota);
    if (dropped)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "http: ... %u lines dropped (more than %d a second)", dropped,
                LOG_PER_SEC);
    char line[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    log_msg(SOS_LOG_DAEMON | level, "http: %s", line);
}

static void fail(http_req_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(http_req_t *r, const char *fmt, ...) {
    if (r->state == HTTP_FAILED || r->state == HTTP_DONE)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->error, sizeof(r->error), fmt, ap);
    va_end(ap);
    r->state = HTTP_FAILED;
    r->end_us = time_us_64();
    say(SOS_LOG_WARNING, "%s %s failed: %s", r->method, r->url.host, r->error);
}

static void finish(http_req_t *r) {
    r->state = HTTP_DONE;
    r->end_us = time_us_64();
    if (r->decoding)
        say(SOS_LOG_INFO, "%s %s: %d, %llu bytes (%llu as gzip), %u ms", r->method, r->url.host,
            r->resp.status, (unsigned long long)r->unz->out_total,
            (unsigned long long)r->resp.body_received, (unsigned)http_elapsed_ms(r));
    else
        say(SOS_LOG_INFO, "%s %s: %d, %llu bytes, %u ms", r->method, r->url.host, r->resp.status,
            (unsigned long long)r->resp.body_received, (unsigned)http_elapsed_ms(r));
}

// The body off the connection is complete. A compressed one isn't done until the decoder has
// given all it holds (read_decoded()).
static void body_ended(http_req_t *r) {
    if (r->decoding)
        r->raw_done = true;
    else
        finish(r);
}

static void drop_decoder(http_req_t *r) {
    if (r->unz) {
        unz_end(r->unz);
        heap_release(HEAP_HTTP, r->unz);
        r->unz = NULL;
    }
    r->decoding = r->raw_done = false;
    r->gz_in_len = 0;
}

// The most a connection about to open asks of one free block (tls_admit.h): its receive window
// with wolfSSL's largest block (under 42 KB), or the card's approved roots file (64 KB at most)
// with its margin.
#define GZIP_BLOCK_LEFT (TLS_HEAP_NEEDED + TLS_SETUP_MARGIN)

// A decoder for this request's answer, taken now or kept from the hop before: true if there is
// one. Only if the heap then still has its reserve and a handshake's room (the connection isn't
// open yet), and the largest free block is still one a connection can ask for: the decoder
// mustn't be why a connection is refused. Otherwise the request doesn't ask for gzip, and
// nothing can fail for memory once a compressed answer is on its way.
static bool take_decoder(http_req_t *r) {
    r->decoding = r->raw_done = false;
    r->gz_in_len = 0;
    if (!HTTP_CAN_GZIP)
        return false;
    if (!r->unz) {
        if (!heap_admits(unz_heap_sram() + heap_reserve() + TLS_HEAP_NEEDED))
            return false;
        r->unz = heap_zalloc(HEAP_HTTP, sizeof(*r->unz));
        if (r->unz && !unz_init(r->unz))
            drop_decoder(r);
    } else if (!heap_admits(heap_reserve() + TLS_HEAP_NEEDED) || !unz_reset(r->unz)) {
        drop_decoder(r);                        // a redirect's next hop: the same question again
    }
    if (r->unz && heap_pool_largest_free(HEAP_POOL_SRAM) < GZIP_BLOCK_LEFT)
        drop_decoder(r);
    return r->unz != NULL;
}

static void refresh_deadline(http_req_t *r) {
    r->deadline_us = time_us_64() + (uint64_t)r->timeout_ms * 1000;
}

// Build the request for r->url and open its connection: at the start, and for each redirect.
// Returns NULL, or what's wrong (then nothing is left allocated in r).
static const char *begin(http_req_t *r, const char *content_type, const char *const *headers,
                         const void *body, size_t body_len) {
    const char *err;
    bool gzip = r->want_gzip && take_decoder(r);
    http_request_t req = {r->method, &r->url, content_type, headers, body_len, gzip};
    // Built straight into the heap buffer, not on the caller's stack, then trimmed to size.
    // the caller's headers: secret (psram.md §3.3)
    r->out = heap_alloc_in(HEAP_HTTP, HEAP_INTERNAL, HTTP_HEAD_MAX + body_len);
    if (!r->out)
        return "out of memory";
    size_t head_len = http_request_build(&req, r->out, HTTP_HEAD_MAX, &err);
    if (!head_len) {
        heap_release(HEAP_HTTP, r->out);
        r->out = NULL;
        return err;
    }
    if (body_len)
        memcpy(r->out + head_len, body, body_len);
    r->out_len = head_len + body_len;
    r->out_sent = 0;
    char *trimmed = heap_realloc(HEAP_HTTP, r->out, r->out_len);
    if (trimmed)
        r->out = trimmed;

    http_resp_init(&r->resp, !strcmp(r->method, "HEAD"));
    r->rx_pos = r->rx_len = 0;
    refresh_deadline(r);
    r->state = HTTP_CONNECTING;
    // No ALPN: HTTP/1.1 is the default without it, and tls/ would refuse a server that
    // doesn't do ALPN at all.
    tls_opts_t to = {.rx_window = r->rx_window};
    r->tls = r->url.plain ? tls_open_plain(r->url.host, r->url.port, &to, r->timeout_ms, r->use)
                          : tls_open_ex(r->url.host, r->url.port, &to, r->timeout_ms, r->use);
    if (!r->tls) {
        heap_release(HEAP_HTTP, r->out);
        r->out = NULL;
        return "out of memory";
    }
    return NULL;
}

http_req_t *http_start(const http_opts_t *o, const char **err) {
    *err = NULL;
    if (o->body_len > HTTP_BODY_MAX) {
        *err = "request body too large";
        return NULL;
    }
    if (o->body_len && !o->body) {
        *err = "no request body";
        return NULL;
    }
    http_req_t *r = heap_zalloc(HEAP_HTTP, sizeof(*r));
    if (!r) {
        *err = "out of memory";
        return NULL;
    }
    r->allow_plain = o->allow_plain;
    r->want_gzip = o->gzip;
    r->use = o->root ? TLS_ROOT : TLS_USER;
    *err = http_url_parse_any(o->url, &r->url, r->allow_plain);
    if (*err) {
        heap_release(HEAP_HTTP, r);
        return NULL;
    }
    snprintf(r->method, sizeof(r->method), "%s", o->method ? o->method : "");
    if (o->max_redirects) {
        if ((strcmp(r->method, "GET") && strcmp(r->method, "HEAD")) || o->body_len ||
            o->content_type || (o->headers && *o->headers)) {
            heap_release(HEAP_HTTP, r);
            *err = "redirects are followed only for GET and HEAD without extra headers";
            return NULL;
        }
        r->max_redirects = o->max_redirects < HTTP_REDIRECTS_MAX ? o->max_redirects
                                                                 : HTTP_REDIRECTS_MAX;
        r->allow_downgrade = o->allow_plain && o->allow_downgrade;
    }
    http_url_format(&r->url, r->url_text, sizeof(r->url_text));
    r->timeout_ms = o->timeout_ms ? o->timeout_ms : HTTP_DEFAULT_TIMEOUT;
    r->rx_window = o->rx_window;
    r->start_us = time_us_64();
    *err = begin(r, o->content_type, o->headers, o->body, o->body_len);
    if (*err) {
        drop_decoder(r);
        heap_release(HEAP_HTTP, r);
        return NULL;
    }
    return r;
}

// Make decrypted bytes available in rx. Returns 1 if there are some, 0 if none yet, or -1 if
// the connection has ended (the request is then HTTP_DONE or HTTP_FAILED).
static int fill(http_req_t *r) {
    if (r->rx_pos < r->rx_len)
        return 1;
    int n = tls_read(r->tls, r->rx, sizeof(r->rx));
    if (n > 0) {
        r->rx_pos = 0;
        r->rx_len = (size_t)n;
        return 1;
    }
    if (n == 0)
        return 0;
    // The connection ended: TLS_CLOSED is close_notify, or the FIN on plain http; TLS_FAILED is
    // a FIN without close_notify on https (or a reset: wolfSSL can't tell them apart), or a
    // reset on plain http. http_resp_end() says whether that completes the response.
    bool plain = r->url.plain;
    bool closed = tls_poll(r->tls) == TLS_CLOSED;
    http_end_t how = closed ? (plain ? HTTP_END_FIN : HTTP_END_CLOSE_NOTIFY)
                            : (plain ? HTTP_END_RESET : HTTP_END_FIN);
    bool to_close = r->resp.state == HTTP_P_BODY_TO_CLOSE;
    const char *why = http_resp_end(&r->resp, plain, how);
    if (!why)
        body_ended(r);
    else if (closed || (to_close && !plain))
        fail(r, "%s", why);
    else
        fail(r, "%s (%s)", why, tls_error(r->tls));
    return -1;
}

static void send_request(http_req_t *r) {
    for (int i = 0; i < 4 && r->out_sent < r->out_len; i++) {
        int n = tls_write(r->tls, r->out + r->out_sent, r->out_len - r->out_sent);
        if (n < 0) {
            fail(r, "sending the request: %s", tls_error(r->tls));
            return;
        }
        if (n == 0)
            return;
        r->out_sent += (size_t)n;
    }
    if (r->out_sent == r->out_len) {
        heap_release(HEAP_HTTP, r->out);
        r->out = NULL;
        r->state = HTTP_WAITING;
    }
}

// The headers of a redirect are in: follow it (a new request on a new connection) or fail.
// The body of the 3xx isn't read.
static void follow_redirect(http_req_t *r) {
    if (r->redirects >= r->max_redirects) {
        fail(r, "too many redirects (more than %u)", (unsigned)r->max_redirects);
        return;
    }
    // The Location is read into rx, whose bytes (the 3xx's body) are dropped anyway.
    const char *why;
    const char *loc = http_resp_location(&r->resp, (char *)r->rx, sizeof(r->rx), &why);
    if (!loc) {
        fail(r, "redirect refused: %s", why ? why : "no Location");
        return;
    }
    http_redirect_t *work = heap_zalloc(HEAP_HTTP, sizeof(*work));
    if (!work) {
        fail(r, "out of memory");
        return;
    }
    why = http_redirect_target(&r->url, loc, r->allow_plain, r->allow_downgrade, r->url_text,
                               sizeof(r->url_text), work);
    heap_release(HEAP_HTTP, work);
    if (why) {
        fail(r, "redirect refused: %s", why);
        return;
    }
    say(SOS_LOG_INFO, "%d redirect to %s", r->resp.status, r->url.host);
    tls_close(r->tls);
    r->tls = NULL;
    r->redirects++;
    why = begin(r, NULL, NULL, NULL, 0);
    if (why)
        fail(r, "%s", why);
}

static void read_headers(http_req_t *r) {
    for (int i = 0; i < 8 && r->state == HTTP_WAITING; i++) {
        if (fill(r) <= 0)
            return;
        const uint8_t *body;
        size_t body_len;
        r->rx_pos += http_resp_feed(&r->resp, r->rx + r->rx_pos, r->rx_len - r->rx_pos, 0,
                                    &body, &body_len);
        if (r->resp.state == HTTP_P_ERROR) {
            fail(r, "bad response: %s", r->resp.error);
        } else if (http_resp_headers_done(&r->resp)) {
            if (r->max_redirects && http_status_redirects(r->resp.status) &&
                (http_resp_has_header(&r->resp, "location") || r->resp.location_left_out)) {
                follow_redirect(r);
                return;
            }
            r->headers_us = r->last_read_us = time_us_64();
            progress_restart(&r->body_progress, (uint32_t)(r->headers_us / 1000));
            refresh_deadline(r);
            // A decoder in hand is for a gzip body. Any other answer (no encoding, or one that
            // wasn't asked for) is read as it comes, and so is one with no body. The parser
            // says which: the Content-Encoding line may not be among the headers kept.
            if (r->unz && r->resp.encoding == HTTP_ENC_GZIP && r->resp.state != HTTP_P_DONE)
                r->decoding = true;
            else
                drop_decoder(r);
            if (r->resp.state == HTTP_P_DONE)
                finish(r);
            else
                r->state = HTTP_BODY;
        }
    }
}

static void check_timeout(http_req_t *r) {
    // A gzip body with data in hand for the caller (in the decoder, in rx, or the body all
    // read) waits for the caller, not for the server.
    if (r->decoding && (r->raw_done || r->gz_in_len || unz_pending(r->unz)))
        return;
    if (r->state < HTTP_DONE && time_us_64() > r->deadline_us) {
        static const char *const what[] = {"connecting", "sending the request",
                                           "waiting for the response", "reading the body"};
        fail(r, "timed out %s", what[r->state]);
    }
}

http_state_t http_poll(http_req_t *r) {
    switch (r->state) {
    case HTTP_CONNECTING: {
        tls_state_t s = tls_poll(r->tls);
        if (s == TLS_FAILED) {
            fail(r, "%s", tls_error(r->tls));
            break;
        }
        if (s == TLS_CLOSED) {
            fail(r, "connection closed during the handshake");
            break;
        }
        if (s != TLS_READY)
            break;
        r->state = HTTP_SENDING;
    }
        // fall through
    case HTTP_SENDING:
        send_request(r);
        if (r->state != HTTP_WAITING)
            break;
        // fall through
    case HTTP_WAITING:
        read_headers(r);
        break;
    default:
        break;
    }
    // In a body only http_read() judges the time: it knows a pause of the caller's, and takes
    // what is there first.
    if (r->state != HTTP_BODY)
        check_timeout(r);
    return r->state;
}

// http_read() for a gzip body: the pieces of the body go to the decoder, whose output is the
// caller's buffer. A piece it hasn't taken whole stays in rx (gz_in) and is given again before
// anything more is read, so the body is still read only as fast as the caller takes the data.
static int read_decoded(http_req_t *r, void *buf, size_t len) {
    for (int i = 0; i < 16; i++) {
        if (r->gz_in_len || unz_pending(r->unz)) {
            size_t made = 0;
            unz_result_t got = unz_feed(r->unz, &r->gz_in, &r->gz_in_len, buf, len, &made);
            if (made) {
                // The floor counts the data the caller gets: compressed bytes that make none
                // (padding without end, say) are no progress.
                progress_add(&r->body_progress, made);
                refresh_deadline(r);            // as a piece of a plain body does
                return (int)made;               // an error found after it is said by the next call
            }
            if (got == UNZ_WAIT) {              // the decoder isn't that far: no data yet, and
                refresh_deadline(r);            // not by the server's fault (the floor goes on:
                break;                          // it ends padding without end)
            }
            if (got == UNZ_FAILED) {
                fail(r, "the compressed answer is damaged: %s", r->unz->error);
                return -1;
            }
            if (r->gz_in_len || unz_pending(r->unz))
                continue;                       // the body isn't over yet
        }
        if (r->raw_done) {
            // An empty body is no gzip data at all, and none is owed.
            if (r->unz->in_total == 0 || unz_finish(r->unz))
                finish(r);
            else
                fail(r, "the compressed answer is damaged: %s", r->unz->error);
            return -1;
        }
        int f = fill(r);
        if (f < 0) {
            if (r->state == HTTP_FAILED)
                return -1;
            continue;                           // ended whole: raw_done
        }
        if (f == 0)
            break;
        r->rx_pos += http_resp_feed(&r->resp, r->rx + r->rx_pos, r->rx_len - r->rx_pos,
                                    sizeof(r->rx), &r->gz_in, &r->gz_in_len);
        if (r->resp.state == HTTP_P_ERROR) {
            r->gz_in_len = 0;
            fail(r, "bad response: %s", r->resp.error);
            return -1;
        }
        if (r->resp.state == HTTP_P_DONE)
            r->raw_done = true;
        if (r->gz_in_len)
            refresh_deadline(r);
    }
    r->starved = true;
    check_timeout(r);
    return r->state == HTTP_FAILED ? -1 : 0;
}

int http_read(http_req_t *r, void *buf, size_t len) {
    if (r->state == HTTP_DONE || r->state == HTTP_FAILED)
        return -1;
    if (r->state != HTTP_BODY) {
        http_poll(r);
        return r->state == HTTP_DONE || r->state == HTTP_FAILED ? -1 : 0;
    }
    if (len == 0)
        return 0;
    // The body's progress floor: a server sending a byte every few seconds never trips the idle
    // timeout. Time the caller spent elsewhere (a pager, the card) isn't the server's: a gap
    // between reads starts the window again. After a read that had nothing the caller waits for
    // the server, a second at a time (SHELL_WAIT_MAX_US): only a gap well over that is a pause.
    uint64_t now = time_us_64();
    uint32_t now_ms = (uint32_t)(now / 1000);
    if (now - r->last_read_us > (r->starved ? 5 * 1000000 : 1000000)) {
        progress_restart(&r->body_progress, now_ms);
        refresh_deadline(r);    // nor the idle timeout's: the server has it all again
    }
    r->last_read_us = now;
    r->starved = false;
    if (!progress_ok(&r->body_progress, now_ms, HTTP_FLOOR_WINDOW_MS, HTTP_FLOOR_BYTES)) {
        fail(r, "the server is too slow: under %u KB in %u s", HTTP_FLOOR_BYTES / 1024,
             HTTP_FLOOR_WINDOW_MS / 1000);
        return -1;
    }
    if (r->decoding)
        return read_decoded(r, buf, len);
    for (int i = 0; i < 16; i++) {
        int f = fill(r);
        if (f < 0)
            return -1;
        if (f == 0)
            break;
        const uint8_t *body;
        size_t body_len;
        r->rx_pos += http_resp_feed(&r->resp, r->rx + r->rx_pos, r->rx_len - r->rx_pos, len,
                                    &body, &body_len);
        if (r->resp.state == HTTP_P_ERROR) {
            fail(r, "bad response: %s", r->resp.error);
            return -1;
        }
        if (r->resp.state == HTTP_P_DONE)
            finish(r);
        if (body_len) {
            memcpy(buf, body, body_len);
            progress_add(&r->body_progress, body_len);
            refresh_deadline(r);
            return (int)body_len;
        }
        if (r->state == HTTP_DONE)
            return -1;
    }
    r->starved = true;
    check_timeout(r);
    return r->state == HTTP_FAILED ? -1 : 0;
}

bool http_decoded(const http_req_t *r) {
    return r->decoding;
}

const http_resp_t *http_response(const http_req_t *r) {
    return &r->resp;
}

const char *http_error(const http_req_t *r) {
    return r->error;
}

const tls_stats_t *http_tls_stats(const http_req_t *r) {
    return r->tls && !tls_is_plain(r->tls) ? tls_stats(r->tls) : NULL;
}

bool http_plain(const http_req_t *r) {
    return r->url.plain;
}

uint32_t http_headers_ms(const http_req_t *r) {
    return r->headers_us ? (uint32_t)((r->headers_us - r->start_us) / 1000) : 0;
}

uint32_t http_elapsed_ms(const http_req_t *r) {
    uint64_t end = r->end_us ? r->end_us : time_us_64();
    return (uint32_t)((end - r->start_us) / 1000);
}

unsigned http_redirects(const http_req_t *r) {
    return r->redirects;
}

const char *http_url(const http_req_t *r) {
    return r->url_text;
}

void http_close(http_req_t *r) {
    if (!r)
        return;
    tls_close(r->tls);
    drop_decoder(r);
    heap_release(HEAP_HTTP, r->out);
    heap_release(HEAP_HTTP, r);
}

// --- the `http` command -----------------------------------------------------------------------------

#define STEP_US 5000

typedef struct {
    http_req_t *req;
    bool head;
    bool shown;                 // status line printed
    char last;                  // last body character printed
    termtext_t body_text;       // UTF-8 state across body pieces
    char buf[512];
    char text[512 + 3];
} http_job_t;

// Write server-supplied text through the terminal filter (shell/termtext.h): no escape
// sequences, raw or UTF-8-encoded C1 controls included. In pieces, and with shell_write
// rather than shell_printf, whose 256-byte buffer would cut long values short
// (Content-Security-Policy, say). `msg`: as a message (shell_ewrite()), not output.
static void write_text(shell_t *sh, const char *s, size_t len, bool msg) {
    void (*put)(shell_t *, const char *, size_t) = msg ? shell_ewrite : shell_write;
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    while (len) {
        size_t n = len < 128 ? len : 128;
        put(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    put(sh, out, termtext_flush(&t, out));
}

// Not when the approved list wasn't used: the error has said so and why, and the root may be in it.
void http_root_hint(shell_t *sh, const char *command, const http_req_t *r) {
    const tls_stats_t *ts = http_tls_stats(r);
    if (!ts || !ts->untrusted || ts->roots_unused)
        return;
    if (ts->untrusted_issuer[0]) {
        shell_eprintf(sh, "%s: no trusted root for ", command);
        write_text(sh, ts->untrusted_issuer, strlen(ts->untrusted_issuer), true);
        shell_ewrite(sh, "\n", 1);
    }
    // The host whose chain failed (the last hop's), and its port: another one may be another server's.
    char port[8] = "";
    if (r->url.port != 443)
        snprintf(port, sizeof(port), ":%u", (unsigned)r->url.port);
    shell_eprintf(sh, "%s: to trust its root, run 'tls roots add %s%s' as root (man tls)\n", command, r->url.host, port);
}

static void print_headers(shell_t *sh, const http_resp_t *p) {
    const char *s = p->hdr, *end = p->hdr + p->hdr_len;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *colon = memchr(s, ':', (size_t)(nl - s));
        shell_write(sh, s, (size_t)(colon - s));            // a token: plain ASCII
        shell_write(sh, ": ", 2);
        write_text(sh, colon + 1, (size_t)(nl - colon), false); // the value and its '\n'
        s = nl + 1;
    }
    // A message, not output: what a pipe gets is the headers themselves.
    if (p->left_out)
        shell_eprintf(sh, "(%u more header line(s) left out: too long to keep)\n", p->left_out);
}

// Body text for the terminal (shell/termtext.h); a UTF-8 character may span two pieces.
static size_t printable(http_job_t *j, size_t n) {
    size_t out = termtext_filter(&j->body_text, (const uint8_t *)j->buf, n, j->text);
    if (out)
        j->last = j->text[out - 1];
    return out;
}

static bool http_job_end(shell_t *sh, http_job_t *j) {
    http_req_t *r = j->req;
    size_t t = termtext_flush(&j->body_text, j->text);     // a UTF-8 character cut off
    if (t) {
        shell_write(sh, j->text, t);
        j->last = j->text[t - 1];
    }
    if (j->shown && j->last && j->last != '\n')
        shell_ewrite(sh, "\n", 1);         // for the screen: never added to the body piped
    // The ending is a message: with `get`/`post` only the body goes down a pipe or into a file.
    if (r->state == HTTP_FAILED) {
        shell_eprintf(sh, "http: %s\n", http_error(r));
        http_root_hint(sh, "http", r);
        shell_job_failed(sh);
    } else {
        const tls_stats_t *ts = http_tls_stats(r);
        char memory[64] = "";                   // a program isn't told (apps/http)
        if (ts && ts->heap_peak)
            snprintf(memory, sizeof(memory), ", wolfSSL heap peak %u KB, largest block %u",
                     (unsigned)((ts->heap_peak + 1023) / 1024), (unsigned)ts->largest_block);
        shell_eprintf(sh, "--- %d, %llu bytes, %u ms (headers after %u ms; TLS 1.%c handshake "
                     "%u ms%s)\n",
                     r->resp.status, (unsigned long long)r->resp.body_received,
                     (unsigned)http_elapsed_ms(r), (unsigned)http_headers_ms(r),
                     ts && ts->tls12 ? '2' : '3',
                     ts ? (unsigned)(ts->handshake_us / 1000) : 0, memory);
        if (ts && ts->cert_known) {
            char until[TZSHOW_LEN] = "?";
            if (ts->cert_not_after)
                tzshow(ts->cert_not_after, TZSHOW_DATE_TIME, until, sizeof(until));
            shell_eprintf(sh, "--- certificate: %s, from %s, valid until %s\n",
                         ts->cert_subject, ts->cert_issuer, until);
        }
    }
    http_close(r);
    heap_release(HEAP_HTTP, j);
    return false;
}

static bool http_step(shell_t *sh, void *arg, bool cancel) {
    http_job_t *j = arg;
    if (cancel) {
        http_close(j->req);
        heap_release(HEAP_HTTP, j);
        return false;
    }
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        http_state_t s = http_poll(j->req);
        if (s == HTTP_FAILED)
            return http_job_end(sh, j);
        if (s < HTTP_BODY) {                    // the answer wakes the loop; the timeouts don't
            shell_job_wait_event(sh, WAKE_NET, time_us_64() + SHELL_WAIT_MAX_US);
            return true;
        }
        if (!j->shown) {
            // The status line: `head`'s output, with the headers; for `get`/`post` a message,
            // so that a pipe carries the body alone (`http get <url> | sha256sum`).
            const http_resp_t *p = http_response(j->req);
            bool msg = !j->head;
            char line[32];
            int len = snprintf(line, sizeof(line), "HTTP/1.%d %d ", p->minor, p->status);
            if (len > 0)
                (msg ? shell_ewrite : shell_write)(sh, line, (size_t)len);
            write_text(sh, p->reason, strlen(p->reason), msg);
            (msg ? shell_ewrite : shell_write)(sh, "\n", 1);
            if (j->head)
                print_headers(sh, p);
            j->shown = true;
        }
        int space = shell_write_space(sh) / 2;          // room for "\n" -> "\r\n"
        if (space < 64) {
            shell_job_wait_room(sh, time_us_64() + SHELL_WAIT_MAX_US);
            return true;                                // wait for the client to read
        }
        size_t want = (size_t)space < sizeof(j->buf) ? (size_t)space : sizeof(j->buf);
        int n = http_read(j->req, j->buf, want);
        if (n < 0)
            return http_job_end(sh, j);
        if (n == 0) {
            shell_job_wait_event(sh, WAKE_NET, time_us_64() + SHELL_WAIT_MAX_US);
            return true;
        }
        size_t t = printable(j, (size_t)n);
        if (t)
            shell_write(sh, j->text, t);
    }
    shell_job_ready(sh);                        // the budget ran out, or someone typed
    return true;
}

void http_command(shell_t *sh, char *args) {
    static const char usage[] = "usage: http get|head <url> | http post <url> <text>\n";
    char *verb = args ? strtok(args, " ") : NULL;
    char *url = verb ? strtok(NULL, " ") : NULL;
    char *text = url ? strtok(NULL, "") : NULL;
    if (!verb || !url) {
        shell_eprintf(sh, "%s", usage);
        shell_job_failed(sh);
        return;
    }
    const char *method = !strcmp(verb, "get") ? "GET" : !strcmp(verb, "head") ? "HEAD"
                       : !strcmp(verb, "post") ? "POST" : NULL;
    if (!method || (!strcmp(method, "POST")) != (text != NULL)) {
        shell_eprintf(sh, "%s", usage);
        shell_job_failed(sh);
        return;
    }
    // Any shell, SSH included: SSH users are the device's trusted owners, and Lua scripts they
    // start can make the same requests (sos.http).
    http_job_t *j = heap_zalloc(HEAP_HTTP, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "http: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    http_opts_t o = {
        .method = method,
        .url = url,
        .content_type = text ? "text/plain; charset=utf-8" : NULL,
        .body = text,
        .body_len = text ? strlen(text) : 0,
        .root = shell_is_root(sh),
    };
    const char *err;
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "http: %s\n", err);
        shell_job_failed(sh);
        heap_release(HEAP_HTTP, j);
        return;
    }
    j->head = !strcmp(method, "HEAD");
    shell_run_job(sh, http_step, j);
}
