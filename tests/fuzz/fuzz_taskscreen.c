// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full screen of a program (src/edit/taskscreen.c and its rows, the host, the frame driver and the
// terminal side, all real) against a program that asks for anything: draws of any bytes, some changed while
// core 0 reads them, requests of any number and size, its end at any moment; with any keys, any size of the
// terminal, a slow channel and memory that runs out. Aborts if the terminal gets anything but text that shows
// as itself and the few sequences SOS sends, if a row is wider than the screen, if an answer breaks its
// promise (edit/taskscreen_abi.h), or if something is kept after the end.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "edit/taskscreen.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "shell/charwidth.h"
#include "shell/keys.h"
#include "shell/shell.h"
#include "shell/termtext.h"

#include "fuzz.h"
#include "heap_fail.h"

static const uint8_t *in;
static size_t in_left;
static uint8_t next(void) { return fuzz_byte(&in, &in_left); }
static unsigned next16(void) {
    unsigned a = next();
    return a | (unsigned)next() << 8;
}

static void must(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "fuzz_taskscreen: %s\n", what);
        abort();
    }
}

// --- the terminal --------------------------------------------------------------------------------

static uint8_t held[64];                    // a sequence or character that isn't whole yet
static size_t nheld;
static unsigned col, widest;                // the cursor's column (from 0); the widest that the screen has been

// A whole sequence at p: one of those that SOS sends?
static bool known(const char *p, size_t n) {
    static const char *const whole[] = {"\x1b[?1049h", "\x1b[?1049l", "\x1b[?7h", "\x1b[?7l", "\x1b[?25h",
                                        "\x1b[?25l", "\x1b[6n", "\x1b[K", "\x1b[J", "\x1b[2J"};
    for (size_t i = 0; i < sizeof(whole) / sizeof(whole[0]); i++)
        if (n == strlen(whole[i]) && !memcmp(p, whole[i], n))
            return true;
    if (p[n - 1] != 'H' && p[n - 1] != 'm')
        return false;
    unsigned v = 0;
    for (size_t i = 2; i < n - 1; i++) {
        if (p[i] == ';') {
            v = 0;
        } else if (p[i] >= '0' && p[i] <= '9') {
            v = v * 10 + (unsigned)(p[i] - '0');
        } else {
            return false;
        }
        if (v > 999)
            return false;
    }
    if (p[n - 1] == 'H')
        col = v ? v - 1 : 0;
    return true;
}

static void terminal(uint8_t c) {
    must(nheld < sizeof(held), "a sequence without an end");
    held[nheld++] = c;
    if (held[0] == 0x1b) {
        if (nheld == 1)
            return;
        must(held[1] == '[', "a sequence SOS doesn't send");
        if (nheld == 2 || c < 0x40)
            return;
        must(known((const char *)held, nheld), "a sequence SOS doesn't send");
        nheld = 0;
        return;
    }
    must(held[0] >= 0x20 && held[0] != 0x7f, "a control");
    size_t n = held[0] < 0x80 ? 1 : held[0] >= 0xf0 ? 4 : held[0] >= 0xe0 ? 3 : 2;
    must(n == 1 || (held[0] >= 0xc2 && held[0] <= 0xf4), "no UTF-8");
    if (nheld < n)
        return;
    uint32_t cp = n == 1 ? held[0] : held[0] & (0x7fu >> n);
    for (size_t i = 1; i < n; i++) {
        must((held[i] & 0xc0) == 0x80, "no UTF-8");
        cp = cp << 6 | (held[i] & 0x3f);
    }
    must(!termtext_hidden(cp), "a character that isn't seen");
    col += (unsigned)charwidth(cp);
    must(col <= widest, "a row wider than the screen");
    nheld = 0;
}

static int room;
static void io_write(void *ctx, const char *s, int n) {
    (void)ctx;
    room -= n;
    // The question for the size may come amid a row that is partly sent (fsterm_step()), even amid one of its
    // sequences: known, and not what this looks for.
    static const char question[] = "\x1b[999;999H\x1b[6n";
    if (n == (int)sizeof(question) - 1 && !memcmp(s, question, (size_t)n))
        return;
    static const char enters[] = "\x1b[?1049h\x1b[?7l";
    if (n == (int)sizeof(enters) - 1 && !memcmp(s, enters, (size_t)n))
        nheld = col = 0;                        // another terminal (KEY_ATTACHED): it has seen nothing yet
    for (int i = 0; i < n; i++)
        terminal((uint8_t)s[i]);
}

// --- the shell -----------------------------------------------------------------------------------

static shell_t sh;
static shell_io_t io = {.write = io_write};
static uint64_t now;
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

uint64_t time_us_64(void) { return now; }
uint64_t shell_now_us(void) { return now; }
int log_pending(void) { return 3; }
void shell_term_flush(shell_t *s) { (void)s; }
int shell_write_space(shell_t *s) { (void)s; return room > 0 ? room : 0; }
void shell_job_wait_until(shell_t *s, uint64_t at) { (void)s; (void)at; }
void shell_job_wait_event(shell_t *s, uint32_t on, uint64_t at) { (void)s; (void)on; (void)at; }
void shell_eprintf(shell_t *s, const char *fmt, ...) { (void)s; (void)fmt; }
void shell_printf(shell_t *s, const char *fmt, ...) { (void)s; (void)fmt; }
void shell_job_failed(shell_t *s) { (void)s; }
void shell_raw_pass_full(shell_t *s) { (void)s; }
void shell_input_drop(shell_t *s, uint32_t n) { (void)s; (void)n; }
void shell_input_lost(shell_t *s, uint32_t n) { (void)s; (void)n; }
void shell_raw_end_key(shell_t *s, char c) { (void)s; (void)c; }
void shell_raw_ctrl_c_first(shell_t *s, bool on) { (void)s; (void)on; }
size_t heap_free(void) { return (size_t)256 * 1024; }
void shell_run_raw(shell_t *s, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)s;
    job = step;
    job_key = key;
    job_arg = arg;
}

// --- the program ---------------------------------------------------------------------------------

static uint8_t *data;                       // SOS_SCREEN_DATA bytes, no more
static taskscreen_req_t req;
static bool asked, there, over;
static uint64_t served;
static unsigned scramble;                   // while rows are taken over: a byte of them changes each time
static int task;                            // its address is the job

static bool t_there(const void *j) { must(j == &task, "another job"); return there; }
static void t_serve(void *j) { must(t_there(j), "a task that was freed"); }
static uint32_t t_drop(void *j) { must(t_there(j), "a task that was freed"); return 1; }
static bool t_over(void *j) { must(t_there(j), "a task that was freed"); return over; }
static bool t_request(void *j, taskscreen_req_t *r) {
    must(t_there(j), "a task that was freed");
    *r = req;
    return asked;
}
static bool known_key(uint32_t k) {
    return k < 0x80 || (k >= SOS_KEY_UP && k <= SOS_KEY_SHIFT_CTRL_END) || k == SOS_KEY_RESIZE ||
           (k >= SOS_KEY_CHAR + 0x80 && k < SOS_KEY_CHAR + 0x110000);
}
static void t_answer(void *j, int32_t value, uint32_t len) {
    must(t_there(j) && asked, "an answer nobody asked for");
    asked = false;
    must(len <= SOS_SCREEN_DATA, "an answer past the data");
    if (value < 0) {
        must(!len, "data with an error");
        return;
    }
    if (req.op == SOS_CALL_SCREEN_KEY) {
        must(value <= SOS_SCREEN_KEYS_MAX && len == 4 + 4 * (uint32_t)value && len <= req.room, "more keys than asked for");
        for (int i = 0; i < value; i++) {
            uint32_t k;
            memcpy(&k, data + 4 + (size_t)i * 4, 4);
            must(known_key(k), "a key without a meaning");
        }
    } else {
        must(len == (req.op == SOS_CALL_SCREEN_OPEN ? 4u : 0), "data nobody asked for");
    }
    if (len)
        must((data[0] | data[1] << 8) >= SCREEN_ROWS_MIN && (data[0] | data[1] << 8) <= SCREEN_ROWS_MAX &&
                 (data[2] | data[3] << 8) >= SCREEN_COLS_MIN && (data[2] | data[3] << 8) <= SCREEN_COLS_MAX,
             "no size of a screen");
}
static uint64_t t_served(void *j) { must(t_there(j), "a task that was freed"); return served; }
static bool t_waits(void *j) { must(t_there(j), "a task that was freed"); return served & 1; }
static bool t_then(shell_t *s, void *arg, bool cancel) {
    (void)s;
    (void)cancel;
    must(arg == &task && !taskscreen_is_open(&task), "the end before the screen has gone");
    int by = taskscreen_ended_by(&task);
    must(by == 0 || by == 0x03 || by == 0x1c, "ended by a key that ends nothing");
    return false;
}

#define OPS(own_ctrl_c) {.there = t_there, .serve = t_serve, .drop_output = t_drop, .over = t_over, .request = t_request, \
                         .answer = t_answer, .waits = t_waits, .served_us = (own_ctrl_c), .then = t_then}
static const taskscreen_ops_t ends = OPS(NULL), own = OPS(t_served);

// Core 1 goes on writing while core 0 takes the rows over.
void *__real_heap_realloc_reserved(heap_tag_t tag, void *p, size_t n);
void *__wrap_heap_realloc_reserved(heap_tag_t tag, void *p, size_t n);
void *__wrap_heap_realloc_reserved(heap_tag_t tag, void *p, size_t n) {
    if (scramble) {
        scramble = scramble * 1103515245u + 12345u;
        data[(scramble >> 16) % SOS_SCREEN_DATA] = (uint8_t)(scramble >> 8);
    }
    return __real_heap_realloc_reserved(tag, p, n);
}

static void ask(uint32_t op, uint32_t len) {
    if (asked)
        return;
    req = (taskscreen_req_t){.op = op, .len = len, .data = data};
    asked = true;
}

// A draw with rows of what the input has, the lengths right unless the input says otherwise.
static void draw(void) {
    size_t n = 0;
    data[n++] = next();
    for (int i = 0; i < 4; i++)
        data[n++] = next();
    for (unsigned rows = next() % 8; rows && n + 4 < SOS_SCREEN_DATA; rows--) {
        unsigned r = next(), want = next(), times = 1 + next() % 32;
        data[n++] = (uint8_t)r;
        data[n++] = r == 255 ? 255 : 0;
        uint8_t *len = data + n;
        n += 2;
        size_t from = n;
        for (unsigned i = 0; i < want && n < SOS_SCREEN_DATA; i++)
            data[n++] = next();
        size_t unit = n - from;
        while (--times && unit && n + unit <= SOS_SCREEN_DATA) {
            memcpy(data + n, data + from, unit);
            n += unit;
        }
        size_t is = n - from;
        len[0] = (uint8_t)is;
        len[1] = (uint8_t)(is >> 8);
    }
    ask(SOS_CALL_SCREEN_DRAW, (uint32_t)n);
}

static void step(void) {
    if (job && !job(&sh, job_arg, false))
        job = NULL;
}

static void act(void) {
    switch (next() % 13) {
    case 0:
    case 1:
        draw();
        break;
    case 2: {                                   // any bytes
        unsigned n = next16() % (SOS_SCREEN_DATA + 1);
        for (unsigned i = 0; i < n && in_left; i++)
            data[i] = next();
        ask(SOS_CALL_SCREEN_DRAW, n);
        break;
    }
    case 3:                                     // any request
        ask(next() & 1 ? SOS_CALL_SCREEN_OPEN + next() % 5 : next(), next() & 1 ? UINT32_MAX : next16());
        req.ms = next() & 1 ? SOS_SCREEN_FOREVER : next();
        req.room = next16() % (SOS_SCREEN_DATA + 1);
        break;
    case 4:
        ask(SOS_CALL_SCREEN_KEY, 0);
        req.ms = next();
        req.room = 4 + 4 * (next() % 80u);
        break;
    case 5:
        for (unsigned n = next(); n && job; n--)
            job_key(&sh, next(), job_arg);
        break;
    case 6:                                     // a key held down
        for (unsigned n = 4 * next(), k = next(); n && job; n--)
            job_key(&sh, (int)k, job_arg);
        break;
    case 7:
        if (job)
            job_key(&sh, 0x100 + next() % 64, job_arg);
        break;
    case 8:
        sh.in.keys.param[0] = (uint16_t)(next16() % 1000);
        sh.in.keys.param[1] = (uint16_t)(next16() % 1000);
        if (sh.in.keys.param[1] > widest)
            widest = sh.in.keys.param[1] < SCREEN_COLS_MAX ? (unsigned)sh.in.keys.param[1] : SCREEN_COLS_MAX;
        if (job)
            job_key(&sh, KEY_CURSOR_POS, job_arg);
        break;
    case 9:
        now += (uint64_t)next() * 50000;
        served += next();
        break;
    case 10:
        heap_fail_nth(next() % 8);
        break;
    case 11:
        scramble = next();
        break;
    default:
        if (next() & 7)
            break;
        if (next() & 1) {
            over = true;
        } else if (there) {                     // `kill`
            there = asked = false;
            taskscreen_forget(&task);
        }
        break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *bytes, size_t size) {
    in = bytes;
    in_left = size;
    memset(&sh, 0, sizeof(sh));
    sh.io = &io;
    now = 1000000;
    served = nheld = col = scramble = 0;
    widest = 80;
    job = NULL;
    there = true;
    over = asked = false;
    uint8_t how = next();
    io.console = how & 2;
    data = malloc(SOS_SCREEN_DATA);
    must(data, "no memory for the test");
    memset(data, 0, SOS_SCREEN_DATA);
    heap_fail_nth(how >> 4);
    room = 4096;
    ask(SOS_CALL_SCREEN_OPEN, 0);
    req.room = 4;
    bool open = taskscreen_start(&sh, how & 1 ? &own : &ends, &task, "x");
    must(open == taskscreen_is_open(&task), "open or not");
    must(open || heap_failed(), "no screen, and nothing missing");
    while (open && job && in_left) {
        act();
        room = how & 4 ? next() * 4 : 4096;
        step();
    }
    heap_fail_nth(0);
    room = 1 << 20;
    if (job && how & 8) {                       // the session ends
        (void)job(&sh, job_arg, true);
        job = NULL;
    }
    over = true;
    for (int i = 0; i < 4; i++)
        step();
    must(!job && !taskscreen_is_open(&task), "a screen that doesn't end");
    must(how & 8 || !nheld, "a sequence cut short at the end");
    must(heap_tag_used(HEAP_EDIT) == 0, "memory kept after the end");
    free(data);
    return 0;
}
