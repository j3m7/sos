// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_sos.c, `import sos` in Python, with the real interpreter. script/script_core1.h's functions
// are stand-ins here; the tables are written by script_info.c, as core 0 writes them.

#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>

#include "net/http_msg.h"
#include "python/py_run.h"
#include "script/script_core1.h"
#include "script/script_hash.h"
#include "script/script_info.h"
#include "test.h"

#define STACK (512 * 1024)

static char out[8192], err[4096], notes[4096];
static size_t out_len, err_len, notes_len;
static bool stop;                               // Ctrl-C: seen at the next check
static const char *refused;                     // every request fails with this
static uint8_t data_buf[SCRIPT_REQ_DATA];
static char *heap;
static size_t heap_size;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    notes_len += (size_t)vsnprintf(notes + notes_len, sizeof(notes) - notes_len, fmt, ap);
    va_end(ap);
}

static const char *http_bad;                    // what core 0's check said of a web request
const char *script_error(void) { return refused ? refused : http_bad ? http_bad : "gone wrong"; }

// --- requests ------------------------------------------------------------------------------------

void script_log(unsigned level, const char *s, size_t len) { note("log %u %.*s;", level, (int)len, s); }

static int health_pages;                        // how many pages sos.health() takes
static bool malformed;

static void check_record(script_info_t *w, const char *name) {
    script_info_open(w, "");
    script_info_str(w, "name", name);
    script_info_str(w, "status", "pass");
    script_info_close(w);
}

script_result_t script_table(script_health_table_t which, uint32_t arg, const uint8_t **data, uint32_t *len) {
    if (refused)
        return SCRIPT_FAILED;
    script_info_t w;
    script_info_begin(&w, data_buf, sizeof(data_buf));
    switch (which) {
    case LH_SENSORS:
        script_info_num(&w, "temp", 23.5);
        script_info_int(&w, "big", INT64_C(1) << 40);
        script_info_int(&w, "low", INT64_MIN);
        script_info_bool(&w, "usb", true);
        break;
    case LH_WIFI:
        script_info_str(&w, "ssid", "caf\xe9");     // not UTF-8
        script_info_str(&w, "state", "gr\xc3\xbcn");
        break;
    case LH_WHO:
        break;                                      // nobody
    case LH_SSH:
        script_info_bool(&w, "running", true);
        script_info_open(&w, "sessions");
        script_info_close(&w);
        script_info_open(&w, "nothing");
        script_info_close(&w);
        break;
    case LH_TLS:
        script_info_open(&w, "builtin");
        script_info_str(&w, "", "R1");
        script_info_str(&w, "", "X1");
        script_info_close(&w);
        break;
    case LH_MEM:
        script_info_open(&w, "heap");
        script_info_int(&w, "used", 5);
        script_info_close(&w);
        break;
    case LH_HEALTH: {
        char name[8];
        snprintf(name, sizeof(name), "c%u", (unsigned)arg);
        script_info_str(&w, "worst", arg ? "fail" : "pass");
        script_info_open(&w, "checks");
        check_record(&w, name);
        script_info_close(&w);
        script_info_int(&w, "next", arg + 1);
        script_info_bool(&w, "more", (int)arg + 1 < health_pages);
        break;
    }
    case LH_DMESG:
        script_info_open(&w, "entries");
        if (arg < 12) {
            script_info_open(&w, "");
            script_info_int(&w, "seq", arg);
            script_info_close(&w);
        }
        script_info_close(&w);
        script_info_int(&w, "cursor", arg + 4);
        script_info_bool(&w, "lost", arg == 4);
        script_info_bool(&w, "more", arg < 8);
        break;
    default:
        script_info_int(&w, "which", which);
    }
    size_t n = script_info_end(&w);
    if (malformed)
        n--;
    // Its own block of just that length, so that ASan sees a byte read past it.
    static uint8_t *block;
    free(block);
    block = malloc(n ? n : 1);
    memcpy(block, data_buf, n);
    *data = block;
    *len = (uint32_t)n;
    return SCRIPT_OK;
}

static unsigned hash_pieces;
static size_t hashed;

script_result_t script_hash_begin(unsigned alg, const void *key, size_t len) {
    note("begin %u %.*s;", alg, (int)(len < 16 ? len : 16), (const char *)key);
    hash_pieces = 0;
    hashed = 0;
    return refused ? SCRIPT_FAILED : len > SCRIPT_REQ_DATA ? SCRIPT_TOO_LONG : SCRIPT_OK;
}

script_result_t script_hash_piece(unsigned alg, const void *data, size_t len) {
    (void)alg;
    CHECK(len > 0 && len <= SCRIPT_REQ_DATA && data);
    hash_pieces++;
    hashed += len;
    return SCRIPT_OK;
}

script_result_t script_hash_file_piece(unsigned alg, const char *path, bool *more) {
    (void)alg;
    note("file %s;", path);
    *more = ++hash_pieces < 3;
    return SCRIPT_OK;
}

script_result_t script_hash_end(const uint8_t **digest, uint32_t *len) {
    static uint8_t d[4];
    memcpy(d, (uint8_t[]){0x0a, 0xff, (uint8_t)hash_pieces, (uint8_t)hashed}, 4);
    *digest = d;
    *len = 4;
    return SCRIPT_OK;
}

bool script_path_to(char to[SCRIPT_REQ_PATH_MAX], const char *p) {
    int n = snprintf(to, SCRIPT_REQ_PATH_MAX, "%s%s", *p == '/' ? "" : "/home/ann/", p);
    return n > 0 && n < SCRIPT_REQ_PATH_MAX;
}

// --- web requests ----------------------------------------------------------------------------------

static struct {
    int status, pieces, piece_len;
    unsigned stop_at;                           // Ctrl-C during this piece; 0: never
    unsigned fail_at;
    bool open, cert;
    int sent, closes;
    uint64_t room;                              // what the first request for a piece said it takes
    script_result_t place;
} web;

script_result_t script_http_start(const http_opts_t *o, script_http_answer_t *a) {
    note("%s %s type=%s body=%.*s(%d) t=%u r=%u;", o->method, o->url, o->content_type ? o->content_type : "-",
         (int)o->body_len, o->body ? (const char *)o->body : "", o->body ? (int)o->body_len : -1,
         (unsigned)o->timeout_ms, o->max_redirects);
    for (int i = 0; o->headers[i]; i++)
        note("[%s]", o->headers[i]);
    if (refused)
        return SCRIPT_FAILED;
    // As core 0's core1_owns(): a body anywhere else is refused.
    CHECK(!o->body || ((const char *)o->body >= heap &&
          (const char *)o->body + o->body_len <= heap + heap_size));
    // Core 0's own check of the method, the type and the headers (net/http.c).
    http_url_t url;
    char request[4096];
    const char *bad = NULL;
    CHECK(!http_url_parse("https://a/", &url));
    http_request_build(&(http_request_t){.method = o->method, .url = &url, .headers = o->headers,
                                         .content_type = o->content_type}, request, sizeof(request), &bad);
    if (bad) {
        http_bad = bad;
        return SCRIPT_FAILED;
    }
    if (strlen(o->url) > 200)
        return SCRIPT_TOO_LONG;
    web.open = true;
    web.sent = 0;
    static const char headers[] = "server:a\nset-cookie:x=1\nset-cookie:y=2\nodd:\xff\nno colon";
    *a = (script_http_answer_t){web.status, "OK", headers, sizeof(headers) - 1, 1};
    return SCRIPT_OK;
}

static const uint8_t *end_payload(void) {
    script_http_stats_t s = {.redirects = 1, .headers_ms = 20, .elapsed_ms = 30, .tls = true,
                             .handshake_us = 5000, .longest_step_us = 7, .heap_peak = 9, .cert = web.cert,
                             .cert_not_after = 1800000000, .cert_subject = "example.org",
                             .cert_issuer = "/CN=R11"};
    memcpy(data_buf, &s, sizeof(s));
    strcpy((char *)data_buf + sizeof(s), "https://last.example/");
    web.open = false;
    return data_buf;
}

script_result_t script_http_next(const uint8_t **data, uint32_t *len, uint64_t room) {
    CHECK(web.open);
    unsigned at = (unsigned)++web.sent;
    // What is still taken: the limit, less each piece given so far.
    if (at == 1)
        web.room = room;
    else
        CHECK_EQ(room, web.room - (uint64_t)(at - 1) * (uint64_t)web.piece_len);
    if (web.stop_at == at) {
        stop = true;
        return SCRIPT_STOPPED;
    }
    if (web.fail_at == at)
        return SCRIPT_FAILED;
    if (web.sent > web.pieces) {
        *len = 0;
        *data = end_payload();
        return SCRIPT_OK;
    }
    memset(data_buf, 'a' + web.sent - 1, sizeof(data_buf));
    data_buf[0] = 0xff;                         // the body is bytes
    *data = data_buf;
    *len = (uint32_t)web.piece_len;
    return SCRIPT_OK;
}

void script_http_close(void) {
    web.closes++;
    web.open = false;
}

bool script_http_is_file(int status) { return status == 200 || status == 203; }

script_result_t script_http_to_file(const char *part, uint64_t limit, uint64_t *total, const uint8_t **end,
                                    script_fail_t *why) {
    note("to %s max %llu;", part, (unsigned long long)limit);
    uint64_t size = (uint64_t)web.pieces * (uint64_t)web.piece_len;
    if (size > limit)
        return SCRIPT_TOO_LARGE;
    if (web.fail_at) {
        strcpy(why->text, "card full");
        return SCRIPT_FAILED;
    }
    *total = size;
    *end = end_payload();
    return SCRIPT_OK;
}

script_result_t script_http_file_done(const char *part, uint64_t total) {
    note("done %s %llu;", part, (unsigned long long)total);
    return SCRIPT_OK;
}

script_result_t script_http_put_in_place(const char *part, const char *file, script_fail_t *why) {
    note("place %s %s;", part, file);
    strcpy(why->text, "no rename");
    return web.place;
}

// --- running a script --------------------------------------------------------------------------------

static void write_text(void *ctx, const char *s, size_t len, bool error) {
    (void)ctx;
    char *to = error ? err : out;
    size_t *n = error ? &err_len : &out_len, cap = error ? sizeof(err) : sizeof(out);
    if (len < cap - *n) {
        memcpy(to + *n, s, len);
        *n += len;
    }
    to[*n] = '\0';
}

static py_stop_t poll(void *ctx) {
    (void)ctx;
    return stop ? PY_INTERRUPT : PY_GO;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    return 1;
}

static const char *stat_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    (void)path;
    *kind = PY_IS_NOTHING;
    return NULL;
}

typedef struct {
    const char *src;
    size_t heap_len;
    py_result_t result;
} job_t;

static void *job(void *arg) {
    job_t *j = arg;
    static const py_ops_t ops = {write_text, poll, NULL, stat_file, seed, NULL};
    heap = malloc(j->heap_len);
    heap_size = j->heap_len;
    j->result = py_run(&(py_script_t){.name = "t.py", .code = j->src, .code_len = strlen(j->src)}, heap,
                       j->heap_len, STACK, &ops, NULL);
    free(heap);
    return NULL;
}

static py_result_t run_in(const char *src, size_t heap_len) {
    out_len = err_len = notes_len = 0;
    http_bad = NULL;
    out[0] = err[0] = notes[0] = '\0';
    stop = false;
    job_t j = {src, heap_len, PY_FAILED};
    pthread_attr_t attr;
    pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * STACK);
    if (pthread_create(&thread, &attr, job, &j) || pthread_join(thread, NULL))
        abort();
    pthread_attr_destroy(&attr);
    return j.result;
}

static py_result_t run(const char *src) { return run_in(src, 256 * 1024); }

static void check_str(const char *actual, const char *expected, int line) {
    test_checks++;
    if (strcmp(actual, expected)) {
        test_failures++;
        printf("%d: %s: got \"%s\", expected \"%s\"\n", line, test_current, actual, expected);
    }
}
#define CHECK_STR(a, b) check_str(a, b, __LINE__)
#define PRINTS(src, text) do { \
        CHECK_EQ(run("import sos\n" src), PY_DONE); CHECK_STR(err, ""); CHECK_STR(out, text); } while (0)
#define FAILS(src, why) do { \
        CHECK_EQ(run("import sos\n" src), PY_FAILED); \
        if (!strstr(err, why)) CHECK_STR(err, why); else test_checks++; } while (0)

static void web_is(int status, int pieces, int piece_len) {
    memset(&web, 0, sizeof(web));
    web.status = status;
    web.pieces = pieces;
    web.piece_len = piece_len;
}

TEST(tables) {
    PRINTS("s = sos.sensors()\nprint(s['temp'], s['big'], s['low'], s['usb'], type(s) is dict)",
           "23.5 1099511627776 -9223372036854775808 True True\n");
    PRINTS("w = sos.wifi.status()\nprint(w['ssid'], w['state'], len(w['state']))", "caf? gr\xc3\xbcn 4\n");
    PRINTS("print(sos.who())\ns = sos.ssh.status()\nprint(s['sessions'], s['nothing'], s['running'])",
           "[]\n[] {} True\n");
    PRINTS("print(sos.tls.roots())", "{'builtin': ['R1', 'X1']}\n");
    PRINTS("m = sos.mem()\ns = m['script']\nprint(m['heap'], 0 < s['used'] < s['limit'] < 262144, len(s))",
           "{'used': 5} True 2\n");
    char expected[128];
    snprintf(expected, sizeof(expected), "%d %d %d %d %d\n", LH_VERSION, LH_RESET, LH_GLITCH, LH_CLOCK, LH_SD);
    PRINTS("fs = sos.version, sos.reset_reason, sos.glitch, sos.clock, sos.sd.info\n"
           "print(*[f()['which'] for f in fs])",
           expected);
    refused = "not now";
    FAILS("sos.sensors()", "OSError: not now\n");
    refused = NULL;
    malformed = true;
    FAILS("sos.tls.roots()", "RuntimeError: malformed answer from core 0");
    FAILS("sos.sensors()", "RuntimeError: malformed answer from core 0");
    malformed = false;
}

TEST(pages) {
    health_pages = 1;
    PRINTS("print(sos.health())", "{'worst': 'pass', 'checks': [{'name': 'c0', 'status': 'pass'}]}\n");
    health_pages = 3;
    PRINTS("h = sos.health()\nprint(h['worst'], [c['name'] for c in h['checks']], len(h))",
           "pass ['c0', 'c1', 'c2'] 2\n");
    health_pages = 1000000;                     // a table that never ends
    CHECK_EQ(run("import sos\nprint(len(sos.health()['checks']) < 200)"), PY_DONE);
    CHECK_STR(out, "True\n");
    PRINTS("print(sos.dmesg())", "([{'seq': 0}, {'seq': 4}, {'seq': 8}], 12, True)\n");
    PRINTS("print(sos.dmesg(8))\nprint(sos.dmesg(12))", "([{'seq': 8}], 12, False)\n([], 16, False)\n");
    FAILS("sos.dmesg(-1)", "OverflowError");
}

TEST(log_and_hashes) {
    PRINTS("sos.log('hello')\nsos.log('bad', 'err')\nsos.log(b'raw', 'debug')", "");
    CHECK_STR(notes, "log 5 hello;log 3 bad;log 7 raw;");
    FAILS("sos.log('x', 'loud')", "ValueError: invalid option 'loud'");
    FAILS("sos.log(5)", "TypeError");
    PRINTS("print(sos.hash('sha256', 'abc'), sos.hash('sha1', b'', True))", "0aff0103 b'\\n\\xff\\x00\\x00'\n");
    CHECK_STR(notes, "begin 1 ;begin 0 ;");
    PRINTS("print(sos.hash('sha512', bytearray(8193)))", "0aff0301\n");
    PRINTS("print(sos.hmac('sha256', 'key', 'abc'))", "0aff0103\n");
    CHECK_STR(notes, "begin 257 key;");
    FAILS("sos.hmac('sha256', bytes(4097), 'abc')", "ValueError: key longer than 4096 bytes");
    FAILS("sos.hash('md5', 'abc')", "ValueError: invalid option 'md5'");
    PRINTS("print(sos.hashfile('f'), sos.hashfile('/g', 'sha1', True)[2])", "0aff0300 3\n");
    CHECK_STR(notes, "begin 1 ;file /home/ann/f;file /home/ann/f;file /home/ann/f;"
                     "begin 0 ;file /g;file /g;file /g;");
    FAILS("sos.hashfile('a\\0b')", "ValueError: 'path' contains a NUL byte");
    FAILS("sos.hashfile('x' * 300)", "ValueError: path too long: xxx");
}

TEST(web_requests) {
    web_is(200, 3, 4000);
    web.cert = true;
    PRINTS("r = sos.http.get('https://a/')\n"
           "print(r['status'], r['reason'], len(r['body']), r['body'][:3], r['url'])\n"
           "print(r['headers'], r['headers_left_out'], r['redirects'], r['headers_ms'], r['elapsed_ms'])\n"
           "t = r['tls']\nprint(t['version'], t['handshake_ms'], t['cert'])",
           "200 OK 12000 b'\\xffaa' https://last.example/\n"
           "{'server': 'a', 'set-cookie': 'x=1, y=2', 'odd': '?'} 1 1 20 30\n"
           "1.3 5 {'subject': 'example.org', 'issuer': '/CN=R11', 'not_after': 1800000000}\n");
    CHECK_STR(notes, "GET https://a/ type=- body=(-1) t=0 r=0;");
    web_is(404, 0, 0);
    PRINTS("r = sos.http.post('https://a/', 'hi', headers={'X-N': 5, 'content-Type': 'a/b', b'Y': 'z'},"
           " timeout=100)\nprint(r['status'], r['body'], 'cert' in r['tls'])", "404 b'' False\n");
    CHECK(strstr(notes, "POST https://a/ type=a/b body=hi(2) t=100 r=0;"));
    CHECK(strstr(notes, "[X-N: 5]") && strstr(notes, "[Y: z]") && !strstr(notes, "ontent"));
    PRINTS("sos.http.head('https://a/', redirects=5)\nsos.http.request('https://b/', body=b'')\n"
           "sos.http.request('https://c/', method='PUT', body=bytearray(b'q'), content_type='t')", "");
    CHECK_STR(notes, "HEAD https://a/ type=- body=(-1) t=0 r=5;POST https://b/ type=- body=(0) t=0 r=0;"
                     "PUT https://c/ type=t body=q(1) t=0 r=0;");
    PRINTS("import sys\nfor b in 'get', 'na' + 'me', b'value', '', sys.version:\n"
           " sos.http.post('https://a/', b)\n"
           "sos.http.get('https://a/', headers={'a': 1.5})", "");
    CHECK(strstr(notes, "body=get(3)") && strstr(notes, "body=name(4)") && strstr(notes, "[a: 1.5]"));
    FAILS("sos.http.get('https://' + 'a' * 300)", "OSError: the URL and the headers are too long");
    refused = "DNS: no such host";
    FAILS("sos.http.get('https://a/')", "OSError: DNS: no such host\n");
    refused = NULL;
}

TEST(web_options) {
    web_is(200, 0, 0);
    FAILS("sos.http.get('a', timeout=0)", "ValueError: 'timeout' must be an integer from 1 to 600000");
    FAILS("sos.http.get('a', redirects=6)", "ValueError: 'redirects' must be an integer from 0 to 5");
    FAILS("sos.http.get('a', method='PUT')", "TypeError: 'method' is for sos.http.request()");
    FAILS("sos.http.post('a', 'b', body='c')", "TypeError: 'body' is given twice");
    FAILS("sos.http.get('a', headers=[1])", "TypeError: 'headers' must be a dict");
    FAILS("sos.http.get('a', headers={'a': None})", "TypeError");
    FAILS("sos.http.get('a', headers={'a': 'b\\0'})", "ValueError: 'a' contains a NUL byte");
    FAILS("sos.http.get('a', headers={str(i): 'x' for i in range(33)})", "ValueError: more than 32 headers");
    FAILS("sos.http.get('a\\0')", "ValueError: 'url' contains a NUL byte");
    FAILS("sos.http.get(5)", "TypeError");
    FAILS("sos.http.get('a', wrong=1)", "TypeError");
    CHECK_STR(notes, "");                       // none of them got as far as a request
    PRINTS("r = sos.http.get('a', headers={str(i): 'x' for i in range(32)})", "");
    CHECK(strstr(notes, "[31: x]"));
}

// Nothing a script gives adds a line of its own to the request.
TEST(web_line_breaks) {
    web_is(200, 0, 0);
    static const char value[] = "OSError: control character in an extra header\n";
    FAILS("sos.http.get('a', headers={'X': 'b\\r\\nHost: c'})", value);
    FAILS("sos.http.get('a', headers={'X': 'b\\n'})", value);
    FAILS("sos.http.get('a', headers={'X': 'b\\rc'})", value);
    static const char name[] = "OSError: bad character in an extra header's name\n";
    FAILS("sos.http.get('a', headers={'X\\r\\nY': 'b'})", name);
    FAILS("sos.http.get('a', headers={'X\\n': 'b'})", name);
    // A line break after a colon in the name is in the value for core 0.
    FAILS("sos.http.get('a', headers={'X: b\\r\\nY': 'c'})", value);
    static const char type[] = "OSError: control character in the content type\n";
    FAILS("sos.http.post('a', 'b', content_type='t\\r\\nY: c')", type);
    FAILS("sos.http.post('a', 'b', headers={'Content-Type': 't\\nY: c'})", type);
    FAILS("sos.http.request('a', method='GET / HTTP/1.1\\r\\nX: b')", "OSError: bad method\n");
    FAILS("sos.http.get('a', headers={'Host': 'c'})", "OSError: that header is set by the client\n");
    CHECK(!web.open);
}

// However it ends, no request stays open.
TEST(web_requests_end) {
    web_is(200, 9, 4096);
    FAILS("sos.http.get('a')", "OSError: response body larger than 32768 bytes (max_body)");
    CHECK(!web.open && web.closes == 1);
    web_is(200, 8, 4096);
    PRINTS("print(len(sos.http.get('a')['body']))", "32768\n");
    CHECK_EQ(web.room, 32768);                  // core 0 is told what is still taken, down to 0
    web_is(200, 1, 5);
    FAILS("sos.http.get('a', max_body=4)", "larger than 4 bytes");
    CHECK_EQ(web.room, 4);
    web_is(200, 1, 5);
    PRINTS("print(len(sos.http.get('a', max_body=5)['body']))", "5\n");
    CHECK_EQ(web.room, 5);
    web_is(200, 5, 100);
    web.fail_at = 3;
    FAILS("sos.http.get('a')", "OSError: gone wrong");
    CHECK(!web.open);
    web_is(200, 5, 100);
    web.stop_at = 2;
    CHECK_EQ(run("import sos\ntry: sos.http.get('a')\nexcept Exception: print('no')\nfinally: print('f')"),
             PY_STOPPED);
    CHECK_STR(out, "f\n");
    CHECK(strstr(err, "KeyboardInterrupt") && !web.open);
    web_is(200, 100, 4096);
    CHECK_EQ(run_in("import sos\ntry: sos.http.get('a', max_body=1000000)\nexcept MemoryError: print('mem')",
                    64 * 1024), PY_DONE);
    CHECK_STR(out, "mem\n");
    CHECK(!web.open);
}

TEST(downloads) {
    web_is(200, 3, 1000);
    PRINTS("r = sos.http.download('https://a/', 'f')\nprint(r['size'], 'body' in r, r['url'])",
           "3000 False https://last.example/\n");
    CHECK(strstr(notes, "to /home/ann/f.part max 2147483647;done /home/ann/f.part 3000;"
                        "place /home/ann/f.part /home/ann/f;"));
    web_is(404, 1, 3);
    PRINTS("r = sos.http.download('https://a/', 'f')\nprint(r['status'], len(r['body']), 'size' in r)",
           "404 3 False\n");
    CHECK(!strstr(notes, "place") && !strstr(notes, "to /"));
    web_is(200, 3, 1000);
    FAILS("sos.http.download('https://a/', 'f', max_body=2999)", "larger than 2999 bytes");
    CHECK(!strstr(notes, "place") && !web.open);
    web.fail_at = 1;
    FAILS("sos.http.download('https://a/', 'f')", "OSError: card full");
    web_is(200, 1, 1);
    web.place = SCRIPT_FAILED;
    FAILS("sos.http.download('https://a/', 'f')", "OSError: no rename");
    web.place = SCRIPT_REMOVED;
    FAILS("sos.http.download('https://a/', '/f')",
          "OSError: no rename: /f was removed; the download is at /f.part");
}

// No memory at any allocation: an error, and nothing left open.
TEST(memory_runs_out) {
    web_is(200, 2, 300);
    web.cert = true;
    health_pages = 3;
    unsigned done = 0, failed = 0;
    for (size_t size = 4 * 1024; size < 24 * 1024; size += 64) {
        py_result_t r = run_in("import sos\nr = sos.http.get('a', headers={'x': 1, 'y': 'z'})\n"
                               "h = sos.health()\n"
                               "s = sos.sensors()\nd = sos.dmesg()\nx = sos.hash('sha1', 'a')", size);
        done += r == PY_DONE;
        failed += r != PY_DONE;
        CHECK(!web.open);
    }
    CHECK(done > 20 && failed > 20);
}

TEST_MAIN(RUN(tables); RUN(pages); RUN(log_and_hashes); RUN(web_requests); RUN(web_options);
          RUN(web_line_breaks);
          RUN(web_requests_end); RUN(downloads); RUN(memory_runs_out);)
