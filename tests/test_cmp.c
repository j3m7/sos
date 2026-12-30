// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cmp (src/files/cmp.c) through the file layer over its card in memory: what it says is what GNU's
// says on a PC for the same files, but for the quotes around a name after "EOF on".

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "files/cmp.h"
#include "fs/fs.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "shell/charwidth.h"
#include "shell/shell.h"
#include "test.h"

// --- what cmp needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 1000;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

static char out[1 << 17];
static size_t out_len;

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

// As shell_core.c's shell_printf(): 256 bytes, a longer line cut to end in a newline.
static void vout(shell_t *sh, const char *fmt, va_list ap) {
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf)) {
        n = (int)sizeof(buf) - 1;
        buf[n - 1] = '\n';
    }
    shell_write(sh, buf, (size_t)n);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

static int failed_calls;
static bool whole;              // ... with a result, the work done

void shell_job_failed(shell_t *s) {
    whole = s->job.whole;
    failed_calls++;
}

// What is piped in: NULL, nothing; else its bytes, `piped_step` at a time, with a wait before each.
static const char *piped;
static size_t piped_step = 1000;
static int piped_end;
static bool piped_waited;
bool shell_input_piped(const shell_t *s) { (void)s; return piped != NULL; }
int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    piped_waited = !piped_waited;
    if (piped_waited)
        return 0;
    size_t n = strlen(piped);
    n = n < len ? n : len;
    n = n < piped_step ? n : piped_step;
    memcpy(buf, piped, n);
    piped += n;
    return n ? (int)n : piped_end;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#define SHELL_PIPE_STUB_OWN_INPUT
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *s) { (void)s; return 4096; }

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

static int steps;
static int change_at;           // the step before which the card changes (0: none)
static int cancel_at;           // the step that gets Ctrl-C (0: none)

static int ready;
void shell_job_ready(shell_t *s) { (void)s; ready++; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        bool cancel = cancel_at && steps == cancel_at;
        if (steps == change_at)
            fs_mem_card_change(true);
        if (!step(sh, arg, cancel))
            return;
        if (cancel || steps >= 1000000) {
            CHECK(!"the job went on");
            return;
        }
    }
}

// --- the shell ------------------------------------------------------------------------------

static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;

static void run(const char *line) {
    char buf[512];
    char *argv[32];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 31; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    ready = 0;
    cmp_commands[0].runv(&sh, argc, argv);
    CHECK_EQ(files_holders(), 0);               // everything is given back, however it ended
    CHECK_EQ(fs_mem_open_files(), 0);
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

#define CHECK_HAS(text) do {                                                                \
        CHECK(strstr(out, (text)) != NULL);                                                 \
        if (!strstr(out, (text)))                                                           \
            fprintf(stderr, "  output: \"%s\"\n  lacks: \"%s\"\n", out, (text));            \
    } while (0)

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(64u << 20);
    fs_mem_set_time(1798329600);            // 2026-12-27 00:00 UTC
    fs_init(&fs_mem_backend);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_ssh;
    strcpy(sh.cwd, "/");
    cancel_at = change_at = 0;
    piped = NULL;
    piped_end = SHELL_IN_END;
}

static void put(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, (const uint8_t *)text, (uint32_t)strlen(text)), FS_OK);
}

TEST(what_it_says_is_gnus) {
    card();
    put("/ab", "ab");
    put("/abc", "abc");
    put("/abd", "abd");
    put("/none", "");
    put("/l1", "a\nb\n");
    put("/l2", "a\nc");
    put("/l3", "a\n");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);
    static const struct { const char *line, *says; int failed; } S[] = {
        {"cmp ab ab", "", 0},           {"cmp none none", "", 0},
        {"cmp abc abd", "abc abd differ: byte 3, line 1\n", 1},
        {"cmp l1 l2", "l1 l2 differ: byte 3, line 2\n", 1},
        {"cmp ab abc", "cmp: EOF on ab after byte 2, in line 1\n", 1},
        {"cmp abc ab", "cmp: EOF on ab after byte 2, in line 1\n", 1},
        {"cmp l1 l3", "cmp: EOF on l3 after byte 2, line 1\n", 1},
        {"cmp none ab", "cmp: EOF on none which is empty\n", 1},
        {"cmp -s ab ab", "", 0},        {"cmp -s ab abc", "", 1},   {"cmp ab abc -s", "", 1},
        {"cmp ab gone", "cmp: gone: no such file\n", 1},
        {"cmp gone ab", "cmp: gone: no such file\n", 1},
        {"cmp -s ab gone", "", 1},
        {"cmp ab/ ab", "cmp: ab/: not a directory\n", 1},
        {"cmp gone/../ab ab", "cmp: gone/../ab: no such file\n", 1},
        {"cmp dir/../ab ab", "", 0},
    };
    for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        sh.job.misused = false;
        run(S[i].line);
        CHECK_OUT(S[i].says);
        CHECK_EQ(failed_calls, S[i].failed);
        CHECK(!sh.job.misused);
        CHECK(!failed_calls || whole != (strstr(S[i].line, "gone") || strchr(S[i].line, '/')));
    }
    run("cmp dir ab");
    CHECK(!strncmp(out, "cmp: dir: ", 10) && failed_calls == 1);
}

TEST(what_is_typed_wrong) {
    card();
    put("/ab", "ab");
    static const char *const bad[] = {"cmp", "cmp -s", "cmp ab ab ab", "cmp -l ab ab", "cmp - -", "cmp -", "cmp ab", "cmp ab -"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        sh.job.misused = false;
        run(bad[i]);
        CHECK(strstr(out, "usage: cmp [-s] <file> <file>, or <command> | cmp [-s] <file>\n") != NULL && sh.job.misused);
    }
}

TEST(it_reads_a_pipe) {
    card();
    put("/f", "one\ntwo\n");
    static const char *const lines[] = {"cmp f", "cmp f -", "cmp - f"};
    for (size_t i = 0; i < 3; i++)
        for (piped_step = 1; piped_step < 10; piped_step += 4) {
            piped = "one\ntwo\n";
            run(lines[i]);
            CHECK_OUT("");
            CHECK_EQ(failed_calls, 0);
            piped = "one\ntxo\n";
            run(lines[i]);
            CHECK(strstr(out, " differ: byte 6, line 2\n") != NULL && failed_calls == 1);
        }
    piped = "one\n";
    piped_end = SHELL_IN_FAILED;                // cut: not "the same as far as it goes"
    run("cmp f -");
    CHECK_OUT("");
    CHECK_EQ(failed_calls, 1);
}

// Bigger than a block and than one step's work, the difference at the end; stopped on the way.
TEST(big_files_take_steps) {
    card();
    static char a[300001];
    memset(a, 'x', 300000);
    for (int i = 99; i < 300000; i += 100)
        a[i] = '\n';
    put("/a", a);
    put("/b", a);
    a[299990] = 'y';
    put("/c", a);
    run("cmp a b");
    CHECK_OUT("");
    CHECK(!failed_calls && steps > 1 && ready == steps - 1);    // no sleep between its steps
    run("cmp a c");
    CHECK_OUT("a c differ: byte 299991, line 3000\n");
    cancel_at = 2;
    run("cmp a b");
    CHECK_OUT("");
    CHECK_EQ(failed_calls, 1);
    cancel_at = 0;
    change_at = 2;
    run("cmp a b");
    CHECK(strstr(out, "cmp: stopped: ") == out && failed_calls == 1);
}

TEST_MAIN(
    RUN(what_it_says_is_gnus);
    RUN(what_is_typed_wrong);
    RUN(it_reads_a_pipe);
    RUN(big_files_take_steps);
)
