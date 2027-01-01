// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/files/unzip.c needs around it on the host, for tests/test_unzip.c and
// tests/fuzz/fuzz_unzip.c, and with HOST_COMMANDS defined what another command's test needs: a shell whose output is kept, a clock, the heap's figure and a log that
// keeps nothing. The card is the file layer's (FS_MEM_SRC); the time zone is tzshow.c's own.

#ifndef SOS_UNZIP_HOST_H
#define SOS_UNZIP_HOST_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/wdog.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/sdcard.h"
#ifdef SOS_TAR_PROGRAM                  // the program in the command's place
#include "tar_program.h"
#endif
#ifndef HOST_COMMANDS
#include "files/unzip.h"
#define HOST_COMMANDS unzip_commands        // run() gives the line to its first entry
#endif
#include "fs/fs_mem.h"
#include "shell/shell.h"

#define T_NOW 1795737600        // 2026-11-27 00:00:00 UTC: what a file closed with no date gets

static uint64_t now_us, tick = 1000;

uint64_t time_us_64(void) {
    return now_us += tick;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

static size_t heap_free_now = 300 * 1024;

size_t heap_free(void) {
    return heap_free_now;
}

static unsigned log_lines;      // lines logged since host_setup(), and the first of them
static char log_first[160];

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    if (!log_lines++)
        vsnprintf(log_first, sizeof(log_first), fmt, ap);
    va_end(ap);
}

static char out[1 << 18];       // what the command printed, cut at the end
static size_t out_len;
static int failed_calls;
static int write_space = 4096;

static void out_clear(void) {
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
}

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

__attribute__((format(printf, 2, 0)))
static void vsay(shell_t *sh, const char *fmt, va_list ap) {
    char buf[512];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsay(sh, fmt, ap);
    va_end(ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsay(sh, fmt, ap);
    va_end(ap);
}

void shell_job_failed(shell_t *s) {
    (void)s;
    failed_calls++;
}

const void *shell_job_owner(shell_t *sh) {
    return sh;
}

void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    shell_eprintf(sh, "%sbusy: %s is running in another shell\n", prefix, other);
}

int shell_write_space(shell_t *sh) {
    (void)sh;
    return write_space;
}

int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    (void)buf;
    (void)len;
    return SHELL_IN_END;
}

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return false;
}

bool shell_errors_kept(shell_t *s) { (void)s; return false; }
bool shell_output_piped(const shell_t *s) {
    (void)s;
    return false;
}

void shell_file_mark(shell_t *s, const char *name, bool many) {
    (void)s;
    (void)name;
    (void)many;
}

bool shell_file_skip(shell_t *s) {
    (void)s;
    return false;
}

bool shell_has_terminal(shell_t *s) {
    (void)s;
    return false;
}

unsigned shell_width(shell_t *s) {
    (void)s;
    return 80;
}

void shell_term_ctl(shell_t *s, const char *seq) {
    (void)s;
    (void)seq;
}

void wdog_feed(void) {}

void shell_job_ready(shell_t *s) {
    (void)s;
}

#define STEPS_MOST 2000000      // a job that takes more never ends

static int steps;
static int cancel_after;        // the job is cancelled after this many steps (0: never)
static const char *cancel_at;   // or before the first step that finds this path on the card
static int swap_after;          // the card is changed after this many (0: never)
static void (*before_step)(void);   // called before each step, if set (a test's own hook)

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 0;; steps++) {
        fs_stat_t at;
        if (before_step)
            before_step();
        if (swap_after && steps == swap_after)      // before a stop at the same step
            fs_mem_card_change(true);
        if ((cancel_after && steps == cancel_after) ||
            (cancel_at && fs_stat(&FS_SYSTEM, cancel_at, &at) == FS_OK)) {
            if (step(sh, arg, true))
                abort();
            return;
        }
        if (!step(sh, arg, false))
            return;
        if (steps > STEPS_MOST)
            abort();
    }
}

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static void host_setup(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_mem_set_time(T_NOW);
    fs_init(&fs_mem_backend);
    heap_free_now = 300 * 1024;
    write_space = 4096;
    cancel_after = swap_after = 0;
    cancel_at = NULL;
    before_step = NULL;
    log_lines = 0;
    log_first[0] = '\0';
    tick = 1000;
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/");
    out_clear();
}

#ifdef SOS_TAR_PROGRAM
// Before a call of the program: here a "step" is a call, and a stop ends the program as a Ctrl-C does.
static bool before_call(int number, const char *path) {
    (void)number;
    (void)path;
    fs_stat_t at;
    if (before_step)
        before_step();
    if (swap_after && steps == swap_after)
        fs_mem_card_change(true);
    if ((cancel_after && steps == cancel_after) || (cancel_at && fs_stat(&FS_SYSTEM, cancel_at, &at) == FS_OK))
        return true;
    steps++;
    return false;
}
#endif

// Run a line: split at spaces, then the command's handler.
static void run(const char *line) {
    char buf[1024];
    char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 15; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_clear();
#ifdef SOS_TAR_PROGRAM
    steps = 0;
    tar_program_before = before_call;
    if (tar_program_run(SOS_TAR_PROGRAM, &sh, argc, argv))
        shell_job_failed(&sh);              // stopped, too
#else
    HOST_COMMANDS[0].runv(&sh, argc, argv);
#endif
}

// Everything the command took is given back.
static bool released(void) {
    return heap_tag_used(HEAP_FILES) == 0 && heap_tag_used(HEAP_ZLIB) == 0 && !files_busy() &&
           !bigjob_running();
}

#endif
