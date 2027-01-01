// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// http as a program: what the firmware's src/net/http.c asks of the shell, its jobs, its memory and its clock. conn.c is the
// connection. The job's steps run one after another here until it is over; where it waits in the firmware, a call waits.
// A stop is SOS's: the program ends where it is, and SOS closes the connection.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include "apps/http/conn.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#include "net/http.h"
#include "time/tzshow.h"

static shell_t shell;
static shell_job_fn step;
static void *job;

// --- time: each look at the clock is a call, so only after one that may have waited ---

static uint64_t clock_us;
static bool clock_old = true;

uint64_t time_us_64(void) {
    if (clock_old) {
        int64_t now = 0;
        sos(SOS_CALL_CLOCK, (uintptr_t)&now, 0, 0, 0);
        clock_us = (uint64_t)now;
        clock_old = false;
    }
    return clock_us;
}

bool loop_step_more(uint64_t t0, uint64_t now, uint64_t budget, unsigned rounds) {
    (void)t0, (void)now, (void)budget, (void)rounds;
    return true;                        // nobody else waits for this program's steps
}

static const char *zone(void) { return getenv("TZ"); }

// --- memory: the program's own ---

void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return calloc(1, n); }
void *heap_alloc_in(heap_tag_t tag, heap_class_t where, size_t n) { (void)tag, (void)where; return malloc(n); }
void *heap_realloc(heap_tag_t tag, void *p, size_t n) { (void)tag; return realloc(p, n); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }

// --- the log: no program writes there ---

bool log_quota_take(log_quota_t *q, unsigned per_sec) { (void)q, (void)per_sec; return false; }
unsigned log_quota_dropped(log_quota_t *q) { (void)q; return 0; }
void log_msg(int priority, const char *fmt, ...) { (void)priority, (void)fmt; }

// --- output ---

static char out[SOS_IO_MAX];
static size_t out_len;

static void put(int file, const char *buf, size_t len) {
    while (len) {
        int n = sos(SOS_CALL_WRITE, (uintptr_t)file, (uintptr_t)buf, len, 0);
        if (n <= 0)
            sos(SOS_CALL_EXIT, 1, 0, 0, 0);     // nobody reads any more
        buf += n;
        len -= (size_t)n;
    }
    clock_old = true;
}

static void flush(void) {
    size_t n = out_len;
    out_len = 0;
    put(1, out, n);
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    while (len) {
        size_t n = sizeof out - out_len < len ? sizeof out - out_len : len;
        memcpy(out + out_len, buf, n);
        out_len += n;
        buf += n;
        len -= n;
        if (out_len == sizeof out)
            flush();
    }
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    flush();
    put(2, buf, len);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[256];                      // as long as the firmware's
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_ewrite(sh, buf, n < (int)sizeof buf ? (size_t)n : sizeof buf - 1);
}

// --- the job ---

int shell_write_space(shell_t *sh) { (void)sh; return SOS_IO_MAX; }
void shell_job_wait_room(shell_t *sh, uint64_t until) { (void)sh, (void)until; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_failed(shell_t *sh) { sh->job.failed = true; }

void shell_run_job(shell_t *sh, shell_job_fn fn, void *arg) {
    (void)sh;
    step = fn;
    job = arg;
}

void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until) {
    (void)sh, (void)classes;
    flush();
    uint64_t now = time_us_64();
    conn_wait(until > now ? (uint32_t)((until - now) / 1000) + 1 : 1);
    clock_old = true;
}

#ifndef __arm__
__attribute__((visibility("default"))) int program_main(int argc, char **argv);
#define main program_main              // the host tests' (tests/test_http_cmd.c)
#endif
// After a failure the output isn't all there should have been: what comes after it on the line is told, as the built-in one's is.
static int ends(void) {
    flush();
    if (shell.job.failed)
        sos(SOS_CALL_OUTPUT_CUT, 0, 0, 0, 0);       // an older SOS doesn't know it, and nobody is told
    return shell.job.failed;
}

int main(int argc, char **argv) {
    tzshow_source(zone);
    // The command takes its line, which the shell makes of the words in the same way.
    size_t len = 1;
    for (int i = 1; i < argc; i++)
        len += strlen(argv[i]) + 1;
    char *line = malloc(len), *at = line;
    if (!line) {
        shell_eprintf(&shell, "http: out of memory\n");
        shell_job_failed(&shell);
        return ends();
    }
    *at = '\0';
    for (int i = 1; i < argc; i++)
        at += sprintf(at, "%s%s", i > 1 ? " " : "", argv[i]);
    http_command(&shell, argc > 1 ? line : NULL);
    while (step && step(&shell, job, false)) {}
    free(line);
    return ends();
}
