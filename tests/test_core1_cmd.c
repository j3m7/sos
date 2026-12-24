// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `core1` and `core1 stop` (src/shell/core1_cmd.c) over fake tasks: each kind of task shows and
// stops itself, one that can do neither is named and left alone, and a wrong word does nothing.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/core1.h"
#include "shell/core1_cmd.h"
#include "test.h"

static char out[512], err[512];
static int failed, shown, stopped;
static const core1_kind_t *now;

static void put(char *buf, const char *fmt, va_list ap) {
    size_t n = strlen(buf);
    vsnprintf(buf + n, sizeof(out) - n, fmt, ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    put(out, fmt, ap);
    va_end(ap);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    put(err, fmt, ap);
    va_end(ap);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed++;
}

const core1_kind_t *core1_kind(void) { return now; }
uint32_t core1_task_seconds(void) { return 7; }

static void show(shell_t *sh) { shell_printf(sh, "script\n"); shown++; }
static void stop(shell_t *sh) { (void)sh; stopped++; }

static const core1_kind_t script = {.name = "lua", .show = show, .stop = stop};
static const core1_kind_t bare = {.name = "psram test"};

static void run(const core1_kind_t *kind, int argc, const char *word, const char *more) {
    static char words[3][8];
    snprintf(words[0], sizeof(words[0]), "core1");
    snprintf(words[1], sizeof(words[1]), "%s", word ? word : "");
    snprintf(words[2], sizeof(words[2]), "%s", more ? more : "");
    char *argv[] = {words[0], word ? words[1] : NULL, more ? words[2] : NULL, NULL};
    out[0] = err[0] = '\0';
    failed = shown = stopped = 0;
    now = kind;
    core1_command(NULL, argc, argv);
}

TEST(nothing_runs) {
    run(NULL, 1, NULL, NULL);
    CHECK(!strcmp(out, "nothing is running on core 1\n") && !err[0] && !failed);
    run(NULL, 2, "stop", NULL);
    CHECK(!out[0] && !strcmp(err, "core1 stop: nothing is running on core 1\n") && failed == 1);
}

TEST(a_task_shows_and_stops_itself) {
    run(&script, 1, NULL, NULL);
    CHECK(shown == 1 && stopped == 0 && !strcmp(out, "script\n") && !failed);
    run(&script, 2, "stop", NULL);
    CHECK(shown == 0 && stopped == 1 && !failed);
}

TEST(a_task_with_neither_is_named_and_left_alone) {
    run(&bare, 1, NULL, NULL);
    CHECK(!strcmp(out, "psram test: running for 7 s\n") && !failed);
    run(&bare, 2, "stop", NULL);
    CHECK(!strcmp(err, "core1 stop: psram test can't be stopped\n") && failed == 1);
}

TEST(wrong_words_do_nothing) {
    run(&script, 2, "halt", NULL);
    CHECK(!strcmp(err, "usage: core1 [stop]\n") && failed == 1 && !shown && !stopped);
    run(&script, 3, "stop", "now");
    CHECK(!strcmp(err, "usage: core1 [stop]\n") && failed == 1 && !shown && !stopped);
}

TEST_MAIN(
    RUN(nothing_runs);
    RUN(a_task_shows_and_stops_itself);
    RUN(a_task_with_neither_is_named_and_left_alone);
    RUN(wrong_words_do_nothing);
)
