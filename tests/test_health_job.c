// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/health_job.c, `health run` and `health full` as a shell job, over the real
// src/core/health.c: what it prints, and what it says when it is stopped, held up or can't start.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "shell/health_job.h"
#include "test.h"

uint64_t fake_now;                          // what time_us_64() says
static uint64_t clock_us(void) { return fake_now; }

static char out[2048], logged[256];
static int failures, room;
static shell_job_fn job;
static void *job_arg;

static void add(char *to, size_t cap, const char *fmt, va_list ap) {
    size_t n = strlen(to);
    vsnprintf(to + n, cap - n, fmt, ap);
}
#define TAKES(name, first, to)                      \
    void name(first, const char *fmt, ...) {        \
        va_list ap;                                 \
        va_start(ap, fmt);                          \
        add(to, sizeof(to), fmt, ap);               \
        va_end(ap);                                 \
    }
TAKES(shell_printf, shell_t *sh __attribute__((unused)), out)
TAKES(shell_eprintf, shell_t *sh __attribute__((unused)), out)
TAKES(shell_log_change, const shell_t *sh __attribute__((unused)), logged)
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failures++;
}
bool shell_job_room(shell_t *sh, int need) {
    (void)sh;
    return room >= need;
}
void shell_run_job(shell_t *sh, shell_job_fn fn, void *arg) {
    (void)sh;
    job = fn;
    job_arg = arg;
}

static int calls, cancels;
static health_step_t check(void **state, bool cancel, health_result_t *res) {
    (void)state;
    if (cancel) {
        cancels++;
        return HEALTH_DONE;
    }
    fake_now += 21000;                      // over a step's budget
    if (++calls % 2)
        return HEALTH_MORE;                 // two steps each
    res->status = HEALTH_PASS;
    snprintf(res->text, sizeof(res->text), "fine");
    return HEALTH_DONE;
}

static shell_t sh;
static void begin(health_job_kind_t kind, const char *name) {
    static const health_check_t checks[] = {
        {.name = "one", .tier = HEALTH_BOOT, .step = check},
        {.name = "two", .tier = HEALTH_FULL, .step = check},
    };
    health_init(checks, 2, clock_us);
    out[0] = logged[0] = '\0';
    calls = cancels = failures = 0;
    room = 1000;
    job = NULL;
    health_job_run(&sh, kind, name);
}
static int steps(void) {
    int n = 1;
    while (job(&sh, job_arg, false) && n < 100)
        n++;
    return n;
}

TEST(a_run_and_a_full_one) {
    begin(HEALTH_JOB_RUN, NULL);
    CHECK(job && !strcmp(logged, "health: run asked"));
    CHECK(strstr(out, "check") && strstr(out, "result\n"));
    CHECK(steps() < 100);
    CHECK_EQ(calls, 2);
    CHECK(strstr(out, "\none ") && !strstr(out, "\ntwo ") && strstr(out, "fine\ndone in 42 ms\n"));
    begin(HEALTH_JOB_FULL, NULL);
    CHECK(!strcmp(logged, "health: full run asked"));
    steps();
    CHECK(strstr(out, "\none ") && strstr(out, "\ntwo ") && strstr(out, "done in 84 ms\n"));
    begin(HEALTH_JOB_RUN, "two");
    CHECK(!strcmp(logged, "health: run asked two"));
    steps();
    CHECK(!strstr(out, "\none ") && strstr(out, "\ntwo "));
    CHECK_EQ(failures, 0);
}

TEST(it_cant_start) {
    begin(HEALTH_JOB_RUN, "three");
    CHECK(!job && failures == 1 && !logged[0]);
    CHECK(!strcmp(out, "no check named three\n"));
    begin(HEALTH_JOB_RUN, NULL);
    shell_job_fn first = job;
    out[0] = '\0';
    health_job_run(&sh, HEALTH_JOB_FULL, NULL);
    CHECK(!strcmp(out, "checks are already running\n") && failures == 1);
    CHECK(job == first && steps() < 100);
}

// No room for a row: no check goes on until the terminal has taken the rows before.
TEST(a_slow_terminal) {
    begin(HEALTH_JOB_RUN, NULL);
    room = 10;
    CHECK(job(&sh, job_arg, false) && job(&sh, job_arg, false));
    CHECK_EQ(calls, 0);
    room = 1000;
    steps();
    CHECK(strstr(out, "done in"));
}

TEST(stopped) {
    begin(HEALTH_JOB_RUN, NULL);
    CHECK(job(&sh, job_arg, false));
    CHECK(!job(&sh, job_arg, true));
    CHECK(strstr(out, "stopped\n") && !strstr(out, "done in"));
    CHECK(cancels == 1 && !health_job_running());
}

// Held for a minute, it has been ended. Another that runs since is left alone, also by a stop.
TEST(held_up) {
    for (int stop = 0; stop < 2; stop++) {
        begin(HEALTH_JOB_RUN, NULL);
        shell_job_fn held = job;
        void *held_arg = job_arg;
        CHECK(held(&sh, held_arg, false));
        fake_now += HEALTH_JOB_IDLE_US + 1;
        health_poll();
        CHECK_EQ(cancels, 1);
        health_job_run(&sh, HEALTH_JOB_FULL, NULL);
        CHECK_EQ(failures, 0);
        out[0] = '\0';
        CHECK(!held(&sh, held_arg, stop));
        CHECK(!strcmp(out, stop ? "stopped\n"
                                : "health: the run was held for a minute and has ended; run it again\n"));
        CHECK_EQ(failures, !stop);
        CHECK(health_job_running() && cancels == 1);
        CHECK(steps() < 100 && strstr(out, "\ntwo ") && strstr(out, "done in"));
    }
}

TEST_MAIN(RUN(a_run_and_a_full_one); RUN(it_cant_start); RUN(a_slow_terminal); RUN(stopped); RUN(held_up);)
