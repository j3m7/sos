// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/question.c: the takeover of an idle question is recorded as a change by whoever
// took it, with their key and address, and names the question's own command: `wifi set` and
// `wifi add` share one question, so the one that takes it over may not be the one that holds it.

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "shell/shell.h"
#include "shell_nth_stub.h"
#include "test.h"

bool shell_question_shown(const shell_t *sh, shell_answer_fn fn) { return sh->ask.fn == fn; }

static char logged[4096];
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    if (n + 256 > sizeof(logged))               // full: the first lines are what a test looks at
        n = strlen(logged) - 200, logged[n] = '\0';
    vsnprintf(logged + n, sizeof(logged) - n - 1, fmt, ap);
    va_end(ap);
    strcat(logged, "\n");
}

static char out[1024];
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    size_t n = strlen(out);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) { (void)sh; }

static void who_ssh(const shell_t *sh, char *o, size_t len) {
    (void)sh;
    snprintf(o, len, "(SHA256:abc laptop) from 192.168.1.5");
}
static const shell_io_t console_io = {.name = "console", .console = true};
static const shell_io_t ssh_io = {.name = "ssh", .console = false, .identity = who_ssh};
static const shell_io_t cron_io = {.name = "cron", .console = false, .unattended = true};
static shell_t con, ssh_sh;

static void step_a(shell_t *sh, char *answer, void *arg) { (void)sh; (void)answer; (void)arg; }
static void step_b(shell_t *sh, char *answer, void *arg) { (void)sh; (void)answer; (void)arg; }
static const shell_answer_fn steps[] = {step_a, step_b};

static void start(void) {
    memset(&con, 0, sizeof(con));
    memset(&ssh_sh, 0, sizeof(ssh_sh));
    con.io = &console_io;
    con.login_uid = SHELL_UID_ROOT;
    snprintf(con.login_user, sizeof(con.login_user), "root");
    ssh_sh.io = &ssh_io;
    ssh_sh.login_uid = SHELL_UID_ROOT;
    snprintf(ssh_sh.login_user, sizeof(ssh_sh.login_user), "root");
    ssh_sh.slot = 2;
    nth_clear();
    nth_bind(&con);
    nth_bind(&ssh_sh);
    nth_now_us = 1000ull * 1000000;
    con.last_input_us = ssh_sh.last_input_us = nth_now_us;
    logged[0] = out[0] = nth_told[0] = '\0';
}

// The console asked with `wifi add`; root over SSH, after 5 idle minutes, takes it with `wifi
// set`: the record names the question's command (wifi add) and who took it, with the key and the
// address; the console's terminal is told the same command.
TEST(a_takeover_is_recorded_by_the_taker_and_names_the_questions_command) {
    start();
    CHECK(!shell_question_taken(&con, "wifi add", SHELL_QUESTIONS(steps)));
    con.ask.fn = step_a;                            // the question is open at the console
    nth_now_us += 5ull * 60 * 1000000;
    CHECK(!shell_question_taken(&ssh_sh, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(con.ask.fn == NULL);
    CHECK(strstr(logged, "wifi add: the question of console, idle for 5 minutes, taken over (by "
                         "`wifi set`), by root (SHA256:abc laptop) from 192.168.1.5\n") != NULL);
    CHECK(strstr(nth_told, "root/2 took over 'wifi add'") != NULL);
    CHECK(strstr(out, "wifi set: took over the question of console") != NULL);
    CHECK(!strcmp(ssh_sh.question_cmd, "wifi set"));        // it asks now, under its own name
}

// The same command on both: nothing to add; and the console taking an SSH shell's question.
TEST(the_same_command_is_named_once) {
    start();
    CHECK(!shell_question_taken(&ssh_sh, "wifi set", SHELL_QUESTIONS(steps)));
    ssh_sh.ask.fn = step_b;
    nth_now_us += 5ull * 60 * 1000000;
    CHECK(!shell_question_taken(&con, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(strstr(logged, "wifi set: the question of root/2, idle for 5 minutes, taken over, by "
                         "root on the console\n") != NULL);
}

// Before 5 minutes: refused, nothing recorded.
TEST(a_refusal_records_nothing) {
    start();
    CHECK(!shell_question_taken(&con, "wifi add", SHELL_QUESTIONS(steps)));
    con.ask.fn = step_a;
    nth_now_us += 4ull * 60 * 1000000;
    CHECK(shell_question_taken(&ssh_sh, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK_EQ(logged[0], 0);
    CHECK(con.ask.fn == step_a);
}

// A scheduled entry of root's is root, but unattended: no one is there to be told, or to answer.
// It never takes over another root shell's idle question, however long it has been idle.
TEST(an_unattended_root_never_takes_a_question_over) {
    start();
    CHECK(!shell_question_taken(&con, "wifi add", SHELL_QUESTIONS(steps)));
    con.ask.fn = step_a;
    nth_now_us += 30ull * 60 * 1000000;
    ssh_sh.io = &cron_io;
    CHECK(shell_question_taken(&ssh_sh, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(con.ask.fn == step_a);
    CHECK_EQ(logged[0], 0);
}

// A scheduled entry never takes a user's either, its own user's or root's.
TEST(an_unattended_shell_never_takes_a_users_question_over) {
    start();
    ssh_sh.login_uid = 1000;
    snprintf(ssh_sh.login_user, sizeof(ssh_sh.login_user), "alice");
    CHECK(!shell_question_taken(&ssh_sh, "mail add", SHELL_QUESTIONS(steps)));
    ssh_sh.ask.fn = step_a;
    ssh_sh.ask.started_us = nth_now_us;
    nth_now_us += 30ull * 60 * 1000000;
    con.io = &cron_io;
    CHECK(shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    con.login_uid = 1000;
    CHECK(shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    CHECK(ssh_sh.ask.fn == step_a);
    CHECK_EQ(logged[0], 0);
    // Nor a command of a pipeline's, a script's or `watch`'s line, which can't ask.
    static max_align_t line[64];
    con.io = &console_io;
    con.login_uid = SHELL_UID_ROOT;
    con.job.chain = (void *)line;
    CHECK(shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    con.job.chain = NULL;
    con.job.route = (void *)line;
    CHECK(shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    con.job.route = NULL;
    con.job.pipe.sink = PIPE_SINK_CAPTURE;
    CHECK(shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    con.job.pipe.sink = PIPE_SINK_TERMINAL;
    CHECK(ssh_sh.ask.fn == step_a);
    CHECK_EQ(logged[0], 0);
    // Someone at a prompt does, and the record says how long it was open.
    CHECK(!shell_question_taken(&con, "mail add", SHELL_QUESTIONS(steps)));
    CHECK(strstr(logged, "mail add: the question of alice/2, open for 5 minutes, taken over, by "
                         "root on the console\n") != NULL);
}

// A question an elevated line of alice's left open is root's, though her shell isn't: she can't take
// it from another session, root can when it was idle, and the record says as whom.
TEST(an_elevated_question_is_roots) {
    start();
    static shell_t alice;
    memset(&alice, 0, sizeof(alice));
    alice.io = ssh_sh.io;
    alice.login_uid = ssh_sh.login_uid = 1000;
    snprintf(alice.login_user, sizeof(alice.login_user), "alice");
    snprintf(ssh_sh.login_user, sizeof(ssh_sh.login_user), "alice");
    nth_bind(&alice);
    ssh_sh.ask.fn = step_a;
    ssh_sh.ask.elevated = true;
    ssh_sh.ask.started_us = nth_now_us;
    CHECK(!shell_is_root(&ssh_sh));
    nth_now_us += 30ull * 60 * 1000000;
    CHECK(shell_question_taken(&alice, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(ssh_sh.ask.fn == step_a && !logged[0]);
    ssh_sh.last_input_us = nth_now_us - 1000000;            // typed at: not idle, however long open
    CHECK(shell_question_taken(&con, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(ssh_sh.ask.fn == step_a);
    ssh_sh.last_input_us = nth_now_us - 6ull * 60 * 1000000;
    alice.job.elevated = true;                              // her own elevated line is root's
    CHECK(!shell_question_taken(&alice, "wifi set", SHELL_QUESTIONS(steps)));
    CHECK(!ssh_sh.ask.fn);
    CHECK(strstr(logged, "taken over, by alice as root (SHA256:abc laptop) from 192.168.1.5\n"));
}

// What is recorded from outside the line says as whom it acted then, not as the line in place now.
TEST(a_record_from_outside_the_line) {
    start();
    ssh_sh.login_uid = 1000;
    snprintf(ssh_sh.login_user, sizeof(ssh_sh.login_user), "alice");
    shell_log_change_as(&ssh_sh, SHELL_UID_ROOT, "x");
    CHECK(strstr(logged, "x, by alice as root (SHA256:abc laptop) from 192.168.1.5\n"));
    logged[0] = '\0';
    ssh_sh.job.elevated = true;
    shell_log_change_as(&ssh_sh, 1000, "y");
    CHECK(strstr(logged, "y, by alice (SHA256:abc laptop) from 192.168.1.5\n"));
    // Root's own login is no "as root", and alice's many lines are limited, her root lines not.
    logged[0] = '\0';
    shell_log_change(&con, "z");
    CHECK(strstr(logged, "z, by root on the console\n"));
    for (unsigned i = 0; i < 500; i++)
        shell_log_change_as(&ssh_sh, 1000, "many");
    CHECK(strstr(logged, "most are left out"));
    logged[0] = '\0';
    shell_log_change(&ssh_sh, "roots");
    CHECK(strstr(logged, "roots, by alice as root"));
}

int main(void) {
    RUN(an_elevated_question_is_roots);
    RUN(a_record_from_outside_the_line);
    RUN(an_unattended_shell_never_takes_a_users_question_over);
    RUN(an_unattended_root_never_takes_a_question_over);
    RUN(a_takeover_is_recorded_by_the_taker_and_names_the_questions_command);
    RUN(the_same_command_is_named_once);
    RUN(a_refusal_records_nothing);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
