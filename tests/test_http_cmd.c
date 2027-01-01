// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The command `http` (src/net/http.c): its words, what it prints where, its exit, and what it makes of a hostile
// server's answer. The connection plays a script and the clock is the test's, so a wait takes no time. The client
// under it has tests of its own (test_http_msg.c, test_http_floor.c, test_http_gzip.c).
//
// The same tests run over the program `http` (apps/http), with SOS_HTTP_PROGRAM its module, loaded anew for each run as SOS does.
// Its calls are served by the firmware's net/progconn.c over the same connection.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "net/http.h"
#include "pico/time.h"
#include "time/tzshow.h"
#include "tls/tls.h"

#include "test.h"
#ifdef SOS_HTTP_PROGRAM
#include <dlfcn.h>
#include <setjmp.h>
#include "core/keyprov.h"
#include "native/abi.h"
#include "net/progconn.h"
#define MEMORY ""                       // what a program isn't told
#define OF_PROGRAM 1
#else
#define MEMORY ", wolfSSL heap peak 3 KB, largest block 2000"
#define OF_PROGRAM 0
#endif

static uint64_t now_us;
uint64_t time_us_64(void) { return now_us; }

size_t heap_free(void) { return 8u << 20; }
size_t heap_largest_free(void) { return 8u << 20; }

// --- the server ------------------------------------------------------------------------------------------

typedef enum { ENDS, CUT, SILENT } ending_t;    // cleanly; without TLS's own end; not at all

static struct {
    const char *head, *body;
    size_t body_len;
    const char *again;                  // after the body, without end
    ending_t ending;
    size_t piece;                       // bytes for a read at most
    uint64_t gap_us;                    // between two pieces
    bool body_gaps;                     // ... of the body only
    const char *refused;                // the connection fails with these words
    unsigned full;                      // so many writes don't fit
    bool no_memory;
} server;

struct tls_conn {
    bool open;
    tls_state_t state;
    size_t at;
    uint64_t ready_at, next_at;
    bool full;                          // it didn't take the last write
    const char *error;
};
static struct tls_conn conn;
static tls_stats_t stats;
static unsigned opened, closed;
static char host[80];
static uint16_t port;
static tls_use_t whose;
static char asked[20000];               // the request
static size_t asked_len;

static size_t answer_len(void) { return server.again ? SIZE_MAX : strlen(server.head) + server.body_len; }
static char answer_at(size_t i) {
    size_t n = strlen(server.head);
    if (i < n)
        return server.head[i];
    i -= n;
    return i < server.body_len ? server.body[i] : server.again[(i - server.body_len) % strlen(server.again)];
}

tls_conn_t *tls_open_ex(const char *name, uint16_t to, const tls_opts_t *o, uint32_t timeout_ms, tls_use_t use) {
    if (server.no_memory)
        return NULL;
    CHECK(!conn.open && (!o || !o->rx_window));
    CHECK_EQ(timeout_ms, 30000);
    conn = (struct tls_conn){ .open = true, .state = TLS_CONNECTING, .ready_at = now_us + 5000, .error = "" };
    snprintf(host, sizeof host, "%s", name);
    port = to;
    whose = use;
    opened++;
    return &conn;
}
tls_conn_t *tls_open_plain(const char *name, uint16_t to, const tls_opts_t *o, uint32_t timeout_ms, tls_use_t use) {
    CHECK(!"http never connects in the clear");
    return tls_open_ex(name, to, o, timeout_ms, use);
}
bool tls_is_plain(const tls_conn_t *c) { (void)c; return false; }
tls_state_t tls_state(const tls_conn_t *c) { return c->state; }
tls_state_t tls_poll(tls_conn_t *c) {
    if (c->state == TLS_CONNECTING && now_us >= c->ready_at) {
        c->state = server.refused ? TLS_FAILED : TLS_READY;
        c->error = server.refused ? server.refused : "";
    }
    return c->state;
}
int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    c->full = server.full > 0;
    if (c->full) {
        server.full--;
        return 0;
    }
    CHECK(asked_len + len < sizeof asked);
    memcpy(asked + asked_len, buf, len);
    asked_len += len;
    asked[asked_len] = '\0';
    return (int)len;
}
// A server answers once it has the request.
static bool asked_whole(void) {
    const char *end = strstr(asked, "\r\n\r\n"), *length = strstr(asked, "Content-Length: ");
    return end && (!length || strlen(end + 4) >= strtoul(length + 16, NULL, 10));
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    if (now_us < c->next_at || !asked_whole())
        return 0;
    size_t left = answer_len() - c->at, n = left < len ? left : len;
    if (!n) {
        if (server.ending == SILENT)
            return 0;
        c->state = server.ending == CUT ? TLS_FAILED : TLS_CLOSED;
        c->error = server.ending == CUT ? "cut" : "";
        return -1;
    }
    n = n < server.piece ? n : server.piece;
    for (size_t i = 0; i < n; i++)
        ((char *)buf)[i] = answer_at(c->at + i);
    c->at += n;
    c->next_at = now_us + (server.body_gaps && c->at < strlen(server.head) ? 0 : server.gap_us);
    return (int)n;
}
const char *tls_error(const tls_conn_t *c) { return c->error; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { (void)c; return &stats; }
void tls_close(tls_conn_t *c) {
    if (!c)
        return;
    CHECK(c->open);
    c->open = false;
    closed++;
}

// Nothing to do until `until`, or until the connection has something.
static void time_goes_on(uint64_t until) {
    uint64_t next = conn.state == TLS_CONNECTING ? conn.ready_at : conn.next_at;
    if (next > now_us && next < until)
        until = next;
    if (conn.full && until > now_us + 10000)
        until = now_us + 10000;         // the other side takes more, which wakes too
    now_us = until > now_us ? until : now_us + 1000;
}

// --- the shell ------------------------------------------------------------------------------------------

typedef struct {
    char text[70000];
    size_t len;
} said_t;
static said_t out, err;                 // the command's output, and its messages
static size_t out_then;                 // the output before the last message

static void add(said_t *s, const char *buf, size_t len) {
    if (len > sizeof s->text - 1 - s->len)
        len = sizeof s->text - 1 - s->len;
    memcpy(s->text + s->len, buf, len);
    s->len += len;
    s->text[s->len] = '\0';
}

static const shell_io_t io = { .name = "ssh" };
static shell_t *sh;
static shell_job_fn step;
static void *job;
static uint64_t wake;                   // the job waits until then; 0: it doesn't
static bool failed;
static unsigned no_room;                // so many looks find no room in the output
void shell_run_job(shell_t *s, shell_job_fn fn, void *arg) { (void)s; step = fn; job = arg; }
void shell_job_wait_event(shell_t *s, uint32_t classes, uint64_t until) { (void)s; CHECK_EQ(classes, WAKE_NET); wake = until; }
void shell_job_wait_room(shell_t *s, uint64_t until) { (void)s; wake = until; }
void shell_job_ready(shell_t *s) { (void)s; }
void shell_job_failed(shell_t *s) { (void)s; failed = true; }
int shell_write_space(shell_t *s) {
    (void)s;
    if (no_room) {
        no_room--;
        return 100;
    }
    return 4096;
}
void shell_write(shell_t *s, const char *buf, size_t len) { (void)s; add(&out, buf, len); }
void shell_ewrite(shell_t *s, const char *buf, size_t len) { (void)s; add(&err, buf, len); out_then = out.len; }
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    char line[256];                     // shell_core.c's
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    shell_ewrite(s, line, strlen(line));
}
static unsigned logged;
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; logged++; }
bool log_quota_take(log_quota_t *q, unsigned per_sec) { (void)q; (void)per_sec; return true; }
unsigned log_quota_dropped(log_quota_t *q) { (void)q; return 0; }
void tzshow(int64_t t, int form, char *buf, unsigned len) {
    CHECK_EQ(form, TZSHOW_DATE_TIME);
    snprintf(buf, len, "<%lld>", (long long)t);
}

// --- a run -----------------------------------------------------------------------------------------------

#define OK "HTTP/1.1 200 OK\r\n"

static void serves(const char *head, const char *body) {
    memset(&server, 0, sizeof server);
    server.head = head;
    server.body = body;
    server.body_len = strlen(body);
    server.piece = 1024;
    stats = (tls_stats_t){ .handshake_us = 120999, .heap_peak = 3000, .largest_block = 2000, .cert_known = true,
                           .cert_subject = "www.example", .cert_issuer = "/C=US/CN=R", .cert_not_after = 1234567890 };
}

static int stop_at = -1;                // a Ctrl-C before this step, or call of the program; -1: none

#ifndef SOS_HTTP_PROGRAM
static void run_it(char *args) {
    step = NULL;
    http_command(sh, args);
    for (int i = 0; step; i++) {
        wake = 0;
        if (!step(sh, job, i == stop_at))
            break;
        if (wake)
            time_goes_on(wake);
        if (now_us > 4000ull * 1000000) {
            CHECK(!"it goes on without end");
            step(sh, job, true);
            break;
        }
    }
}
#else
static progconn_t conns;
static jmp_buf over;
static int calls, exit_status;
static int refuse_at = -1, refuse_with; // this call is answered with that
static int refuse_number = -1;          // each call of this number is, but for the output
static bool said_cut;                   // it told SOS that its output isn't all there should have been
static size_t cut_then;                 // ... after so much of output and messages
static bool refused_print;              // ... and it was to print something
static bool no_reader;                  // of the output
static bool older;                      // a firmware whose CONN_INFO ends where it did before 2027

// The program's memory: an allocation from `fail_from` on, `fail_many` of them, is refused.
static int allocations, fail_from = -1, fail_many;
static bool refused(void) {
    int n = allocations++;
    return fail_from >= 0 && n >= fail_from && n - fail_from < fail_many;
}
#define EXPORTED __attribute__((visibility("default")))
EXPORTED void *program_malloc(size_t n);
EXPORTED void *program_calloc(size_t n, size_t size);
EXPORTED void *program_realloc(void *p, size_t n);
void *program_malloc(size_t n) { return refused() ? NULL : malloc(n); }
void *program_calloc(size_t n, size_t size) { return refused() ? NULL : calloc(n, size); }
void *program_realloc(void *p, size_t n) { return refused() ? NULL : realloc(p, n); }

void keyprov_wipe(void *p, size_t len) { memset(p, 0, len); }
void tzshow_source(const char *(*rule)(void)) { (void)rule; }       // the module's tzshow() is the test's
// For a connection that begins in the clear: http has none.
int tls_clear_read(tls_conn_t *c, void *buf, size_t len) { (void)c; (void)buf; (void)len; abort(); }
int tls_clear_write(tls_conn_t *c, const void *buf, size_t len) { (void)c; (void)buf; (void)len; abort(); }
void tls_clear_fail(tls_conn_t *c, const char *why) { (void)c; (void)why; abort(); }
bool tls_start_tls(tls_conn_t *c) { (void)c; abort(); }

__attribute__((visibility("default"))) int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d);
int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    static uint8_t data[SOS_IO_MAX];
    (void)d;
    if (calls == stop_at)
        longjmp(over, 1);
    if (now_us > 4000ull * 1000000 || calls > 400000) {
        CHECK(!"it goes on without end");
        longjmp(over, 1);
    }
    if (calls++ == refuse_at && number != SOS_CALL_EXIT && number != SOS_CALL_CLOSE) {
        refused_print = number == SOS_CALL_WRITE && a <= 2;
        return refuse_with;
    }
    if (number == refuse_number && (number != SOS_CALL_WRITE || a > 2))
        return refuse_with;
    progconn_tick(&conns);
    openfiles_req_t q = { .number = (uint32_t)number, .arg = { (uint32_t)a } };
    void *to = NULL;
    switch (number) {
    case SOS_CALL_EXIT:
        exit_status = (int)a;
        longjmp(over, 1);
    case SOS_CALL_OUTPUT_CUT:
        if (older)
            return -SOS_ENOSYS;
        said_cut = true;
        cut_then = out.len + err.len;
        return 0;
    case SOS_CALL_CLOCK:
        *(int64_t *)a = (int64_t)now_us;
        return 0;
    case SOS_CALL_SLEEP:
        now_us += a;
        return 0;
    case SOS_CALL_WRITE:
        CHECK(c <= sizeof data);
        if (a == 1 || a == 2) {
            if (a == 1 && no_reader)
                return -SOS_EIO;
            (a == 1 ? shell_write : shell_ewrite)(sh, (const char *)b, c);
            return (int)c;
        }
        memcpy(data, (const void *)b, q.len = (uint32_t)c);
        break;
    case SOS_CALL_CONNECT:
        memcpy(data, (const void *)a, q.len = (uint32_t)b);
        break;
    case SOS_CALL_POLL:
        q.arg[0] = (uint32_t)c;
        memcpy(data, to = (void *)a, q.len = (uint32_t)(b * sizeof(sos_poll_t)));
        break;
    case SOS_CALL_CONN_INFO:
        if (older && c > offsetof(sos_conn_info_t, cert_not_after))
            c = offsetof(sos_conn_info_t, cert_not_after);
        // fall through
    case SOS_CALL_READ:
        to = (void *)b;
        q.arg[1] = (uint32_t)c;
        break;
    case SOS_CALL_CLOSE:
        break;
    default:
        printf("call %d\n", number);
        abort();
    }
    if (refuse_at >= 0 && !progconn_takes(&q))      // CONNECT was answered with a number that is no connection's
        return -SOS_EBADF;
    CHECK(progconn_takes(&q));
    openfiles_ans_t ans;
    uint64_t due;
    while (!progconn_serve(&conns, &q, data, now_us, &ans, &due)) {
        time_goes_on(due);
        progconn_tick(&conns);
    }
    if (to && ans.len)
        memcpy(to, data, ans.len);
    return ans.value;
}

#if defined(__SANITIZE_ADDRESS__)       // a program that is stopped gives nothing back: on a board its memory goes whole
#include <sanitizer/lsan_interface.h>
#define LEAKS(on) ((on) ? __lsan_enable() : __lsan_disable())
#else
#define LEAKS(on) ((void)0)
#endif

static void run_it(char *args) {
    char name[] = "http", *argv[40] = { name };
    int argc = 1;
    // Words as the shell makes them, but for a text with more than one space, which is typed in quotes.
    for (char *w = args ? strtok(args, " ") : NULL; w; w = argc == 3 && !strcmp(argv[1], "post") ? strtok(NULL, "") : strtok(NULL, " "))
        argv[argc++] = w;
    void *of = dlopen(SOS_HTTP_PROGRAM, RTLD_NOW | RTLD_LOCAL);
    int (*start)(int, char **) = NULL;
    if (of)
        *(void **)&start = dlsym(of, "program_main");
    if (!start) {
        printf("%s\n", dlerror());
        abort();
    }
    memset(&conns, 0, sizeof conns);
    conns.root = shell_is_root(sh);
    said_cut = false;
    calls = allocations = 0;
    volatile int status = exit_status = -1;
    LEAKS(false);
    if (!setjmp(over))
        status = start(argc, argv);
    else
        status = exit_status;
    LEAKS(true);
    failed = status != 0;
    progconn_end(&conns);
    dlclose(of);
}
#endif

static void run(const char *line) {
    char args[8000];
    snprintf(args, sizeof args, "%s", line);
    now_us = 1000000;
    out.len = err.len = asked_len = opened = closed = logged = 0;
    out.text[0] = err.text[0] = asked[0] = host[0] = '\0';
    failed = false;
    memset(&conn, 0, sizeof conn);
    run_it(*line ? args : NULL);
    CHECK_EQ(opened, closed);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
}

// The times are the clock's, not the command's: each number before " ms" is N.
static const char *messages(void) {
    static char to[sizeof err.text];
    size_t n = 0;
    for (const char *s = err.text; *s; ) {
        size_t d = strspn(s, "0123456789");
        if (d && !strncmp(s + d, " ms", 3)) {
            to[n++] = 'N';
            s += d;
        } else {
            to[n++] = *s++;
        }
    }
    to[n] = '\0';
    return to;
}

static void expect(const char *what, const char *want_out, const char *want_err, bool want_failed) {
    bool good = !strcmp(out.text, want_out) && !strcmp(messages(), want_err) && failed == want_failed;
    if (!good)
        printf("%s, pieces of %zu:\n--- output\n%.600s\n--- expected\n%.600s\n--- messages\n%.600s\n--- expected\n%.600s\n--- failed: %d\n",
               what, server.piece, out.text, want_out, messages(), want_err, failed);
    CHECK(good);
    CHECK(!err.len || out_then == out.len);     // the last message comes after all output
#ifdef SOS_HTTP_PROGRAM
    // The command behind it, or the file, is told of a failure as by the built-in one (shell_job_failed()), and when all is printed.
    CHECK_EQ(said_cut, want_failed && !older);
    CHECK(!said_cut || cut_then == out.len + err.len);
#endif
}

#define ENDING(status, bytes) "--- " status ", " bytes " bytes, N ms (headers after N ms; TLS 1.3 handshake N ms" MEMORY ")\n" CERTIFICATE
#define CERTIFICATE "--- certificate: www.example, from /C=US/CN=R, valid until <1234567890>\n"

// --- the tests ------------------------------------------------------------------------------------------

TEST(words) {
    static const char usage[] = "usage: http get|head <url> | http post <url> <text>\n";
    static const char *const bad[] = { "", " ", "get", "head", "post", "put https://a/ x", "GET https://a/", "get https://a/ x",
                                       "head https://a/ x", "post https://a/", "https://a/" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        serves(OK "\r\n", "");
        run(bad[i]);
        expect(bad[i], "", usage, true);
        CHECK_EQ(opened, 0);
    }
    static const struct { const char *line, *why; } urls[] = {
        { "get http://a/", "http: plain http isn't supported: use https://\n" },
        { "get ftp://a/", "http: the URL must start with https://\n" },
        { "get a", "http: the URL must start with https://\n" },
        { "get https:///x", "http: no host name\n" },
        { "get https://me@a/", "http: user names in URLs aren't supported\n" },
        { "get https://[::1]/", "http: IPv6 addresses aren't supported\n" },
        { "get https://a:0/", "http: bad port\n" },
        { "get https://a:65536/", "http: bad port\n" },
        { "get https://a_b/", "http: bad character in the host name\n" },
    };
    for (size_t i = 0; i < sizeof urls / sizeof *urls; i++) {
        serves(OK "\r\n", "");
        run(urls[i].line);
        expect(urls[i].line, "", urls[i].why, true);
        CHECK_EQ(opened, 0);
    }
}

TEST(get_gives_the_body_and_says_the_rest) {
    serves(OK "Content-Length: 6\r\nX-Some: thing\r\n\r\n", "hello\n");
    run("get https://WWW.example/a?b=c#d");
    expect("get", "hello\n", "HTTP/1.1 200 OK\n" ENDING("200", "6"), false);
    CHECK(!strcmp(asked, "GET /a?b=c HTTP/1.1\r\nHost: www.example\r\nUser-Agent: sos\r\nAccept-Encoding: identity\r\n"
                         "Connection: close\r\n\r\n"));
    CHECK(!strcmp(host, "www.example") && port == 443);
    CHECK_EQ(opened, 1);
    CHECK_EQ(logged, !OF_PROGRAM);
    serves("HTTP/1.0 404 Not Found\r\n\r\n", "gone");       // an answer like any other; no end of line in the output
    run("get https://a:8443");
    expect("404", "gone", "HTTP/1.0 404 Not Found\n\n" ENDING("404", "4"), false);
    CHECK(port == 8443 && strstr(asked, "GET / HTTP/1.1\r\nHost: a:8443\r\n"));
    serves(OK "Content-Length: 0\r\n\r\n", "");
    run("get https://a/");
    expect("nothing", "", "HTTP/1.1 200 OK\n" ENDING("200", "0"), false);
    serves("HTTP/1.1 204\r\n\r\n", "");                     // no reason
    run("get https://a/");
    expect("no reason", "", "HTTP/1.1 204 \n" ENDING("204", "0"), false);
}

TEST(head_gives_the_headers) {
    serves(OK "Content-Length: 600\r\nX-Some:   Thing  \r\nx-some: again\r\n\r\n", "");
    run("head https://a/");
    expect("head", "HTTP/1.1 200 OK\ncontent-length: 600\nx-some: Thing\nx-some: again\n", ENDING("200", "0"), false);
    CHECK(!strncmp(asked, "HEAD / HTTP/1.1\r\n", 17));
}

TEST(post_sends_the_text) {
    serves(OK "Content-Length: 3\r\n\r\n", "ok\n");
    run("post https://a/x {\"a\": 1}  two");                // what is behind the address is the text, as it is
    expect("post", "ok\n", "HTTP/1.1 200 OK\n" ENDING("200", "3"), false);
    CHECK(!strcmp(asked, "POST /x HTTP/1.1\r\nHost: a\r\nUser-Agent: sos\r\nAccept-Encoding: identity\r\nConnection: close\r\n"
                         "Content-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\n{\"a\": 1}  two"));
}

TEST(the_last_lines) {
    serves(OK "\r\n", "x\n");
    stats.tls12 = true;
    stats.cert_not_after = 0;
    run("get https://a/");
    expect("TLS 1.2", "x\n", "HTTP/1.1 200 OK\n--- 200, 2 bytes, N ms (headers after N ms; TLS 1.2 handshake N ms" MEMORY ")\n"
           "--- certificate: www.example, from /C=US/CN=R, valid until ?\n", false);
    CHECK(strstr(err.text, "handshake 120 ms"));
    serves(OK "\r\n", "x\n");
    stats.cert_known = false;
    run("get https://a/");
    expect("an unread certificate", "x\n", "HTTP/1.1 200 OK\n--- 200, 2 bytes, N ms (headers after N ms; TLS 1.3 handshake N ms" MEMORY ")\n",
           false);
}

TEST(roots_connection) {
    serves(OK "\r\n", "");
    sh->login_uid = 0;
    run("get https://a/");
    CHECK_EQ(whose, TLS_ROOT);
    sh->login_uid = 1000;
    run("get https://a/");
    CHECK_EQ(whose, TLS_USER);
}

TEST(no_connection) {
    serves(OK "\r\n", "");
    server.refused = "TLS handshake: the server's certificate has expired (or this board's clock is ahead) (-151)";
    run("get https://a/");
    expect("refused", "", "http: TLS handshake: the server's certificate has expired (or this board's clock is ahead) (-151)\n", true);
    CHECK_EQ(asked_len, 0);
    stats.untrusted = true;
    strcpy(stats.untrusted_issuer, "/CN=R\033[2J\xc2\x9b");       // the filter is the command's too
    run("get https://a:8443/");
    expect("no root", "", "http: TLS handshake: the server's certificate has expired (or this board's clock is ahead) (-151)\n"
           "http: no trusted root for /CN=R.[2J.\nhttp: to trust its root, run 'tls roots add a:8443' as root (man tls)\n", true);
    stats.untrusted_issuer[0] = '\0';
    run("get https://a/");
    CHECK(strstr(err.text, "http: to trust its root, run 'tls roots add a' as root") && !strstr(err.text, "no trusted root for"));
    stats.roots_unused = "no SD card";
    run("get https://a/");
    CHECK(!strstr(err.text, "tls roots add"));
    serves(OK "\r\n", "");
    server.no_memory = true;
    run("head https://a/");
    expect("no memory", "", "http: out of memory\n", true);
}

TEST(hostile_answers) {
#define S OK "Content-Length: "
#define C OK "Transfer-Encoding: chunked\r\n\r\n"
    static const struct { const char *what, *head, *body; ending_t ending; const char *out, *reason; } T[] = {
        // cut, and what was there before is shown
        { "nothing", "", "", ENDS, "", "connection closed before the response ended" },
        { "nothing, cut", "", "", CUT, "", "connection ended before the response did (cut)" },
        { "the status line ends", "HTTP/1.1 20", "", ENDS, "", "connection closed before the response ended" },
        { "the headers end", OK "X-A: b\r\nX-", "", CUT, "", "connection ended before the response did (cut)" },
        { "the body ends early", S "10\r\n\r\n", "abc", ENDS, "abc", "connection closed before the response ended" },
        { "the body is cut", S "10\r\n\r\n", "abc", CUT, "abc", "connection ended before the response did (cut)" },
        { "no length and no TLS end", OK "\r\n", "abc", CUT, "abc", "connection closed without close_notify: the response may be incomplete" },
        { "a chunk is cut", C "5\r\n", "abc", ENDS, "abc", "connection closed before the response ended" },
        { "no last chunk", C "3\r\n", "abc\r\n", ENDS, "abc", "connection closed before the response ended" },
        // lengths
        { "more than the length", S "3\r\n\r\n", "abcdef", ENDS, "abc", NULL },
        { "a negative length", S "-5\r\n\r\n", "abc", ENDS, "", "bad response: bad Content-Length" },
        { "a length with a sign", S "+5\r\n\r\n", "abc", ENDS, "", "bad response: bad Content-Length" },
        { "a length over 64 bits", S "18446744073709551617\r\n\r\n", "abc", ENDS, "", "bad response: bad Content-Length" },
        { "no length in it", S "\r\n\r\n", "abc", ENDS, "", "bad response: bad Content-Length" },
        { "two lengths", S "3\r\nContent-Length: 4\r\n\r\n", "abcd", ENDS, "", "bad response: conflicting Content-Length headers" },
        { "the same length twice", S "3\r\nContent-Length: 3\r\n\r\n", "abc", ENDS, "abc", NULL },
        { "a length and chunks", S "3\r\nTransfer-Encoding: chunked\r\n\r\n", "abc", ENDS, "", "bad response: response has both Content-Length and chunked encoding" },
        { "another coding", OK "Transfer-Encoding: gzip, chunked\r\n\r\n", "abc", ENDS, "", "bad response: unsupported Transfer-Encoding" },
        // chunks
        { "chunks", C, "3;x=y\r\nabc\r\n2\r\nde\r\n0\r\nT: v\r\n\r\n", SILENT, "abcde", NULL },
        { "no size", C, "\r\nabc", ENDS, "", "bad response: bad chunk size" },
        { "a size that is none", C, "xyz\r\n", ENDS, "", "bad response: bad chunk size" },
        { "a negative size", C, "-3\r\nabc", ENDS, "", "bad response: bad chunk size" },
        { "a huge size", C, "ffffffffffffffff1\r\nabc", ENDS, "", "bad response: chunk too large" },
        { "more than its size", C, "2\r\nabc\r\n0\r\n\r\n", ENDS, "ab", "bad response: missing CRLF after a chunk" },
        // lines
        { "another protocol", "SSH-2.0-OpenSSH_9.9\r\n", "", ENDS, "", "bad response: bad status line" },
        { "HTTP/2", "HTTP/2.0 200 OK\r\n\r\n", "", ENDS, "", "bad response: bad status line" },
        { "a status over 599", "HTTP/1.1 999 OK\r\n\r\n", "", ENDS, "", "bad response: bad status code" },
        { "a switch of protocols", "HTTP/1.1 101 Go\r\n\r\n", "", ENDS, "", "bad response: unexpected 101 Switching Protocols" },
        { "a control byte in a header", OK "X-A: \033[2J\r\n\r\n", "", ENDS, "", "bad response: control character in the response headers" },
        { "a control byte in the status line", "HTTP/1.1 200 \033]0;x\a\r\n\r\n", "", ENDS, "", "bad response: control character in the response headers" },
        { "a CR alone", OK "X-A: b\rX-B: c\r\n\r\n", "", ENDS, "", "bad response: CR without LF in the response headers" },
        { "a folded line", OK "X-A: b\r\n c\r\n\r\n", "", ENDS, "", "bad response: folded header lines aren't supported" },
        { "no name", OK ": b\r\n\r\n", "", ENDS, "", "bad response: bad header line" },
        // more than one answer
        { "after a 100", "HTTP/1.1 100 Continue\r\nX: y\r\n\r\n" S "3\r\n\r\n", "abc", ENDS, "abc", NULL },
        { "a second answer", S "3\r\n\r\n", "abc" OK "\r\nmore", ENDS, "abc", NULL },
    };
    static const size_t pieces[] = { 1, 7, 1024 };
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        for (size_t k = 0; k < 3; k++) {
            serves(T[i].head, T[i].body);
            server.ending = T[i].ending;
            server.piece = pieces[k];
            run("get https://a/");
            char want[900] = "", ending[200];
            // A first chunk's size that is wrong: whether the status line is shown depends on whether it came with the headers.
            bool either = T[i].reason && !T[i].out[0] && !strcmp(T[i].head, C);
            if (T[i].out[0] || !T[i].reason || (either && !strncmp(err.text, "HTTP/", 5)))
                strcpy(want, "HTTP/1.1 200 OK\n");
            size_t n = strlen(T[i].out);
            if (n && T[i].out[n - 1] != '\n')
                strcat(want, "\n");
            if (T[i].reason) {
                snprintf(ending, sizeof ending, "http: %s\n", T[i].reason);
                strcat(want, ending);
            } else {
                snprintf(ending, sizeof ending, "%zu bytes, ", n);
                CHECK(strstr(err.text, ending));
                const char *last = strstr(messages(), "--- ");      // the_last_lines has its words
                strcat(want, last ? last : "(no last line)");
            }
            expect(T[i].what, T[i].out, want, T[i].reason != NULL);
            CHECK_EQ(opened, 1);
        }
}

TEST(redirects_are_shown_and_not_followed) {
    static const char *const to[] = { "https://evil.example/", "http://a/", "file:///etc/x", "//evil.example/", "/else" };
    for (size_t i = 0; i < sizeof to / sizeof *to; i++) {
        char head[200], want[200];
        snprintf(head, sizeof head, "HTTP/1.1 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\n\r\n", to[i]);
        snprintf(want, sizeof want, "HTTP/1.1 302 Found\nlocation: %s\ncontent-length: 0\n", to[i]);
        serves(head, "");
        run("head https://a/");
        expect(to[i], want, ENDING("302", "0"), false);
        CHECK(opened == 1 && !strcmp(host, "a"));
    }
}

TEST(what_a_terminal_acts_on) {
    serves("HTTP/1.1 200 \xc2\x9b" "2J\xe2\x80\xaeok\r\nX-A: \xc2\x9d" "0;t\xe2\x80\x8b\xff" "b\r\n\r\n", "");
    run("head https://a/");
    expect("head", "HTTP/1.1 200 .2J.ok\nx-a: .0;t..b\n", ENDING("200", "0"), false);
    run("get https://a/");
    expect("get", "", "HTTP/1.1 200 .2J.ok\n" ENDING("200", "0"), false);
    for (size_t piece = 1; piece < 25; piece++) {
        serves(OK "\r\n", "a\033[31mb\a\b\177\xc2\x9b" "2Jc\xe2\x80\xae" "d\xc3\xa9\n\t");
        server.piece = piece;
        run("get https://a/");
        expect("body", "a.[31mb....2Jc.d\xc3\xa9\n\t", "HTTP/1.1 200 OK\n\n" ENDING("200", "23"), false);
        serves(OK "\r\n", "a\xe2\x82");               // cut in a character
        server.piece = piece;
        run("get https://a/");
        expect("body", "a.", "HTTP/1.1 200 OK\n\n" ENDING("200", "3"), false);
    }
}

TEST(headers_over_the_limits) {
    static char head[40000];
    size_t n = (size_t)sprintf(head, OK "X-First: 1\r\nX-Long: ");
    memset(head + n, 'v', 5000);
    strcpy(head + n + 5000, "\r\nX-Last: 2\r\n\r\n");
    serves(head, "");
    run("head https://a/");
    expect("a line of 5 KB", "HTTP/1.1 200 OK\nx-first: 1\nx-last: 2\n",
           "(1 more header line(s) left out: too long to keep)\n" ENDING("200", "0"), false);
    static const char *const endless[] = { "X-A: b\r\n", "v", "HTTP/1.1 100 Continue\r\n\r\n" };
    static const char *const starts[] = { OK, OK "X-Long: ", "" };
    for (size_t i = 0; i < 3; i++) {
        serves(starts[i], "");
        server.again = endless[i];
        run("get https://a/");
        expect("headers without end", "", "http: bad response: response headers too long\n", true);
        CHECK(conn.at < 40000);
    }
}

TEST(times) {
    serves(OK "\r\n", "abc");
    server.ending = SILENT;
    run("get https://a/");
    expect("the body stops", "abc", "HTTP/1.1 200 OK\n\nhttp: timed out reading the body\n", true);
    CHECK(now_us > 30000000 && now_us < 35000000);
    serves("", "");
    server.ending = SILENT;
    run("get https://a/");
    expect("no answer", "", "http: timed out waiting for the response\n", true);
    serves(OK "\r\n", "");
    server.again = "drip\n";
    server.piece = 1;
    server.gap_us = 2000000;
    server.body_gaps = true;
    run("get https://a/");
    CHECK(failed && strstr(err.text, "http: the server is too slow: under 4 KB in 60 s\n"));
    CHECK(now_us > 60000000 && now_us < 70000000);
}

TEST(slow_ends) {
    serves(OK "Content-Length: 6\r\n\r\n", "hello\n");
    server.full = 3;
    server.gap_us = 700000;
    server.piece = 5;
    no_room = 4;
    run("post https://a/ text");
    expect("slow", "hello\n", "HTTP/1.1 200 OK\n" ENDING("200", "6"), false);
    size_t n = strlen(asked);
    CHECK(n > 8 && !strcmp(asked + n - 8, "\r\n\r\ntext"));
}

#ifdef SOS_HTTP_PROGRAM
// Whatever a call answers, all goes well, or the program ends by itself and says why. Only when it can't print it ends without a word.
TEST(program_each_call_refused_once) {
    static const int with[] = { -SOS_EAGAIN, -SOS_EIO, -SOS_EBADF, -SOS_ENOMEM, -SOS_ENOSYS, 0 };
    for (size_t w = 0; w < sizeof with / sizeof *with; w++) {
        refuse_with = with[w];
        for (refuse_at = 0; ; refuse_at++) {
            serves(OK "Content-Length: 6\r\n\r\n", "hello\n");
            refused_print = false;
            run("post https://a/ text");
            if (calls <= refuse_at)
                break;
            bool whole = !strcmp(out.text, "hello\n") && strstr(err.text, "--- 200, 6 bytes");
            bool said = failed && (refused_print || strstr(err.text, "http: "));
            if (!whole && !said)
                printf("call %d answered %d: [%s] [%s]\n", refuse_at, refuse_with, out.text, err.text);
            CHECK(whole || said);
        }
        CHECK(refuse_at > 8);
    }
    refuse_at = -1;
}

TEST(program_without_memory) {
    for (fail_many = 1; fail_many < 1000; fail_many += 998)     // one is refused, or all from there on
        for (fail_from = 0; ; fail_from++) {
            serves(OK "Content-Length: 6\r\n\r\n", "hello\n");
            run("post https://a/ text");
            if (allocations <= fail_from)
                break;
            if (failed)
                expect("no memory", "", "http: out of memory\n", true);
            else                        // what only makes a block smaller isn't missed
                expect("no memory", "hello\n", "HTTP/1.1 200 OK\n" ENDING("200", "6"), false);
        }
    CHECK(fail_from >= 4);
    fail_from = -1;
}

TEST(program_says_what_an_old_firmware_lacks) {
    serves(OK "\r\n", "");
    refuse_at = 0;
    refuse_with = -SOS_ENOSYS;
    for (; refuse_at < 4 && (!refuse_at || !strstr(err.text, "this firmware")); refuse_at++)
        run("get https://a/");
    refuse_at = -1;
    expect("no calls", "", "http: this firmware has no connections for programs\n", true);
}

TEST(program_on_an_older_firmware) {
    older = true;
    serves(OK "Content-Length: 3\r\n\r\n", "ok\n");
    run("get https://a/");
    CHECK(!failed && !strcmp(out.text, "ok\n"));
    CHECK(strstr(err.text, "TLS 1.3 handshake 0 ms)\n"));
    CHECK(strstr(err.text, "--- certificate: www.example, from /C=US/CN=R, valid until ?\n"));
    server.refused = "no trusted root";
    run("get https://a/");
    expect("no root", "", "http: no trusted root\n", true);
    older = false;
}

TEST(program_ends_at_once_when_a_write_fails) {
    serves(OK "\r\n", "");
    refuse_number = SOS_CALL_WRITE;
    refuse_with = -SOS_EIO;
    run("get https://a/");
    refuse_number = -1;
    expect("a write fails", "", "http: sending the request: the server ended the connection\n", true);
    CHECK(now_us - 1000000 < 1000000);
}

// The time passes by sleeping, not by asking again and again.
TEST(program_pauses_when_poll_is_refused) {
    serves(OK "\r\n", "");
    server.ending = SILENT;
    server.head = "";
    refuse_number = SOS_CALL_POLL;
    refuse_with = -SOS_EINVAL;
    run("get https://a/");
    refuse_number = -1;
    CHECK(failed && err.len);
    CHECK(now_us - 1000000 > 5000000);
    CHECK((uint64_t)calls < (now_us - 1000000) / 20000);        // a few for each pause of 200 ms
}

TEST(program_ends_when_nobody_reads) {
    serves(OK "\r\n", "");
    server.again = "on and on\n";
    no_reader = true;
    run("get https://a/");
    no_reader = false;
    CHECK(failed && !out.len && conn.at < 20000);
}
#endif

// More than a program's call takes at once. It waits for room, not for an answer that can't come yet.
TEST(a_long_text_goes_out_whole) {
    char line[7000] = "post https://a/ ";
    size_t n = strlen(line);
    for (size_t i = 0; i < 6000; i++)
        line[n + i] = (char)('a' + i % 23);
    for (unsigned full = 0; full < 9; full++) {
        serves(OK "Content-Length: 3\r\n\r\n", "ok\n");
        server.full = full;
        run(line);
        expect("a long text", "ok\n", "HTTP/1.1 200 OK\n" ENDING("200", "3"), false);
        CHECK(!strcmp(strstr(asked, "\r\n\r\n") + 4, line + n));
        CHECK(now_us - 1000000 < 500000);
    }
}

TEST(a_long_body_comes_whole) {
    static char body[60001];
    for (size_t i = 0; i < 60000; i++)
        body[i] = i % 61 == 60 ? '\n' : (char)('!' + i % 90);
    for (size_t piece = 1000; piece < 20000; piece += 2999) {
        serves(OK "Content-Length: 60000\r\n\r\n", body);
        server.piece = piece;
        run("get https://a/");
        CHECK_EQ(out.len, 60000);
        CHECK(!strcmp(out.text, body) && !failed);
    }
}

TEST(stopped_at_any_time) {
    int steps = 0;
    for (stop_at = 0; stop_at < 200; stop_at++) {
        serves(OK "\r\n", "");
        server.again = "on and on\n";
        server.gap_us = 1000;
        run("get https://a/");          // run() sees that nothing is left
        CHECK(!strstr(err.text, "---"));
        steps += out.len > 0;
    }
    stop_at = -1;
    CHECK(steps > (OF_PROGRAM ? 50 : 100));
}

TEST_MAIN(
    sh = calloc(1, sizeof *sh);
    sh->io = &io;
    sh->login_uid = 1000;
    RUN(words);
    RUN(get_gives_the_body_and_says_the_rest);
    RUN(head_gives_the_headers);
    RUN(post_sends_the_text);
    RUN(the_last_lines);
    RUN(roots_connection);
    RUN(no_connection);
    RUN(hostile_answers);
    RUN(redirects_are_shown_and_not_followed);
    RUN(what_a_terminal_acts_on);
    RUN(headers_over_the_limits);
    RUN(times);
    RUN(slow_ends);
    RUN(a_long_text_goes_out_whole);
    RUN(a_long_body_comes_whole);
    RUN(stopped_at_any_time);
#ifdef SOS_HTTP_PROGRAM
    RUN(program_each_call_refused_once);
    RUN(program_without_memory);
    RUN(program_says_what_an_old_firmware_lacks);
    RUN(program_on_an_older_firmware);
    RUN(program_ends_at_once_when_a_write_fails);
    RUN(program_pauses_when_poll_is_refused);
    RUN(program_ends_when_nobody_reads);
#endif
    free(sh);
)
