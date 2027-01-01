// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_io.c in Python, with the real interpreter: input(), sys.stdin and the rest, and `time`, with
// stand-ins for what core 0 answers and for the clock.

#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>

#include "pico/stdlib.h"
#include "python/py_run.h"
#include "script/script_core1.h"

#include "test.h"

#define STACK (512 * 1024)

static char out[8192], err[4096];
static size_t out_len, err_len;
static bool stop;

static script_told_t told;
script_told_t *script_me = &told;
static const char *why;
static const char *piped;               // what comes through a pipe; NULL: nobody asked for it
static size_t piece;                    // ... so many bytes at a time
static const char *answers[8];          // the person's lines; NULL: the end of input
static unsigned asked;
static char prompts[256];
static int64_t clock_now;               // 0: not set
static uint64_t us;                     // since the start; waiting moves it on
static bool stop_in_wait;

const char *script_error(void) { return why; }

script_result_t script_stdin(uint32_t most, const uint8_t **data, uint32_t *len) {
    size_t n = strlen(piped ? piped : "");
    if (piped && *piped == '!') {
        why = "input failed";
        return SCRIPT_FAILED;
    }
    n = n < piece ? n : piece;
    n = n < most ? n : most;
    *data = (const uint8_t *)piped;
    *len = (uint32_t)n;
    if (piped)
        piped += n;
    return SCRIPT_OK;
}

script_result_t script_ask(const char *prompt, const char **line, size_t *len) {
    CHECK(strlen(prompt) <= SCRIPT_INPUT_PROMPT_MAX && !strchr(prompt, '\n'));
    if (piped) {
        why = "nobody to ask";
        return SCRIPT_FAILED;
    }
    snprintf(prompts + strlen(prompts), sizeof(prompts) - strlen(prompts), "[%s]", prompt);
    const char *a = answers[asked++];
    if (a && !strcmp(a, "^C")) {
        stop = true;
        why = "interrupted";
        return SCRIPT_FAILED;
    }
    *line = a;
    *len = a ? strlen(a) : 0;
    return SCRIPT_OK;
}

script_result_t script_time(int64_t *t) {
    why = "the clock isn't set";
    *t = clock_now;
    return clock_now ? SCRIPT_OK : SCRIPT_FAILED;
}

uint64_t time_us_64(void) { return us; }
uint64_t script_now_us(void) { return us; }

script_result_t script_wait_until(uint64_t until) {
    if (stop_in_wait) {
        stop = true;
        return SCRIPT_STOPPED;
    }
    us = until > us ? until : us;
    return SCRIPT_OK;
}

// --- running a script --------------------------------------------------------------------------------

static char messages[64];           // what went to sys.stderr: in `out` too, where it came

static void write_text(void *ctx, const char *s, size_t len, py_text_t what) {
    const bool error = what == PY_REPORT;
    (void)ctx;
    if (what == PY_ERR)
        snprintf(messages + strlen(messages), sizeof(messages) - strlen(messages), "%.*s", (int)len, s);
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
    char *heap = malloc(j->heap_len);
    j->result = py_run(&(py_script_t){.name = "t.py", .code = j->src, .code_len = strlen(j->src)}, heap,
                       j->heap_len, STACK, &ops, NULL);
    free(heap);
    return NULL;
}

static py_result_t run_in(const char *src, size_t heap_len) {
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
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
        CHECK_EQ(run(src), PY_DONE); CHECK_STR(err, ""); CHECK_STR(out, text); } while (0)
#define FAILS(src, why) do { \
        CHECK_EQ(run(src), PY_FAILED); \
        if (!strstr(err, why)) CHECK_STR(err, why); else test_checks++; } while (0)

static void reset(void) {
    piped = NULL;
    piece = 4096;
    memset(answers, 0, sizeof(answers));
    asked = 0;
    prompts[0] = '\0';
    clock_now = 1766638800;             // 2025-12-25 05:00:00 UTC
    us = 5000000;
    stop_in_wait = false;
    memset(&script_job, 0, sizeof(script_job));
}

TEST(ask) {
    reset();
    answers[0] = "Ann";
    answers[1] = "";
    answers[2] = "gr\xc3\xbcn";
    PRINTS("print(input('Name? '), repr(input()), input('one\\ntwo\\n> '), sep='|')",
           "one\ntwo\nAnn|''|gr\xc3\xbcn\n");
    CHECK_STR(prompts, "[Name? ][][> ]");
    reset();
    answers[0] = "x";
    PRINTS("print(input('p' * 100 + ':'))", "pppppppppppppppppppppppppppppppppppppppppppppppppp"
           "pppppppppppppppppppppppppppppppppppppppppppppppppp:x\n");
    CHECK_STR(prompts, "[]");
    reset();
    FAILS("input()", "EOFError");
    reset();
    answers[0] = "^C";
    CHECK_EQ(run("try: input()\nexcept Exception: print('no')"), PY_STOPPED);
    CHECK_STR(out, "");
}

TEST(pipe) {
    for (piece = 1; piece < 6; piece++) {
        size_t p = piece;
        reset();
        piece = p;
        piped = "one\ntwo\n\nlast";
        PRINTS("import sys\n"
               "print([input('?'), input()], sys.stdin.readline(), sys.stdin.read(), sys.stdin.read())",
               "['one', 'two'] \n last \n");
        reset();
        piece = p;
        piped = "one\ntwo\nlast";
        PRINTS("import sys\nfor l in sys.stdin: print(repr(l))", "'one\\n'\n'two\\n'\n'last'\n");
        reset();
        piece = p;
        piped = "a\nb";
        CHECK_EQ(run("while True: print(input())"), PY_FAILED);
        CHECK_STR(out, "a\nb\n");
        CHECK(strstr(err, "EOFError: nobody to ask"));
    }
    reset();
    piped = "";
    PRINTS("import sys\nprint(repr(sys.stdin.read()), sys.stdin.readlines())", "'' []\n");
    piped = "!";
    FAILS("import sys\nsys.stdin.read()", "OSError: input failed");
    piped = "!";
    FAILS("input()", "OSError: input failed");
}

TEST(output) {
    reset();
    PRINTS("import sys\nprint(sys.stdout.write('a\\n'), file=sys.stderr)\nprint('b', end='', file=sys.stdout)\n"
           "sys.stdout.flush()", "a\n2\nb");
    CHECK_STR(messages, "2\n");
    FAILS("import sys\nsys.stdin.write('a')", "AttributeError");
}

TEST(calendar) {
    reset();
    PRINTS("import time\nprint(time.time(), time.gmtime(), time.localtime() == time.gmtime())",
           "1766638800 (2025, 12, 25, 5, 0, 0, 3, 359) True\n");
    strcpy(script_job.tz_name, "America/Los_Angeles");
    strcpy(script_job.tz_rule, "PST8PDT,M3.2.0,M11.1.0");
    PRINTS("import time\nprint(time.localtime(), time.localtime(1751000000), time.mktime(time.localtime()))\n"
           "print(time.mktime((2025, 7, 4, 12, 0, 0)), time.mktime((2025, 14, -1, 25, 61, 61, 0, 0)))",
           "(2025, 12, 24, 21, 0, 0, 2, 358) (2025, 6, 26, 21, 53, 20, 3, 177) 1766638800\n"
           "1751655600 1769853721\n");
    static const int64_t at[] = {0, -1, 951782399, 951782400, 1709164800, -2203891200, 4107542400, 253402300800,
                                 -62135596801, 86399, 68256000};
    char src[128], want[128];
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        time_t t = (time_t)at[i];
        struct tm m;
        gmtime_r(&t, &m);
        snprintf(src, sizeof(src), "import time\nprint(time.gmtime(%lld))", (long long)at[i]);
        snprintf(want, sizeof(want), "(%d, %d, %d, %d, %d, %d, %d, %d)\n", m.tm_year + 1900, m.tm_mon + 1,
                 m.tm_mday, m.tm_hour, m.tm_min, m.tm_sec, (m.tm_wday + 6) % 7, m.tm_yday + 1);
        PRINTS(src, want);
    }
    PRINTS("import time\nprint(time.gmtime(1.9)[5], time.gmtime(-0.5)[5])", "1 59\n");
    FAILS("import time\ntime.gmtime(1 << 60)", "OverflowError");
    FAILS("import time\ntime.gmtime(1 << 90)", "OverflowError");
    FAILS("import time\ntime.gmtime(float('nan'))", "OverflowError");
    // Classes made from numbers: the number they hold, whatever their methods say.
    PRINTS("import time\nclass I(int):\n def __int__(s): return 2**63 - 1\nclass F(float): pass\n"
           "print(time.gmtime(I(86400))[:3], time.localtime(I(86400)) == time.localtime(86400), time.gmtime(F(1.9))[5], time.gmtime(True)[5])",
           "(1970, 1, 2) True 1 1\n");
    FAILS("import time\nclass I(int):\n def __int__(s): return 0\ntime.gmtime(I(1 << 60))", "OverflowError");
    FAILS("import time\ntime.mktime((1 << 30, 1, 1, 0, 0, 0))", "OverflowError");
    FAILS("import time\ntime.mktime((2025, 1))", "TypeError");
    clock_now = 0;
    FAILS("import time\ntime.time()", "OSError: the clock isn't set");
}

TEST(waiting) {
    reset();
    PRINTS("import time\na = time.ticks_ms(), time.ticks_us()\ntime.sleep(2)\ntime.sleep(0.5)\n"
           "time.sleep_ms(3)\ntime.sleep_us(7)\ntime.sleep(-1)\ntime.sleep(-0.5)\n"
           "print(time.ticks_diff(time.ticks_ms(), a[0]), time.ticks_diff(time.ticks_us(), a[1]))",
           "2503 2503007\n");
    us = ((uint64_t)1 << 30) * 1000 - 5000;     // ticks_ms wraps meanwhile
    PRINTS("import time\na = time.ticks_ms()\ntime.sleep_ms(10)\nb = time.ticks_ms()\n"
           "print(a, b, time.ticks_diff(b, a), time.ticks_diff(a, b), time.ticks_add(a, 10) == b,"
           " time.ticks_add(b, -10) == a)",
           "1073741819 5 10 -10 True True\n");
    FAILS("import time\ntime.sleep(float('inf'))", "OverflowError");
    FAILS("import time\ntime.sleep(float('nan'))", "OverflowError");
    FAILS("import time\ntime.sleep('1')", "TypeError");
    stop_in_wait = true;
    CHECK_EQ(run("import time\ntry: time.sleep(9)\nexcept Exception: print('no')"), PY_STOPPED);
    CHECK_STR(out, "");
}

TEST_MAIN(RUN(ask); RUN(pipe); RUN(output); RUN(calendar); RUN(waiting);)
