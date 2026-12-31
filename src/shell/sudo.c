// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See sudo.h. The password's check and its count are core/sudocheck.c's.

#include "shell/sudo.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "core/sudocheck.h"

const char *sudo_rest(const char *line) {
    if (strncmp(line, "sudo", 4) || (line[4] && line[4] != ' '))
        return NULL;
    return line + 4 + strspn(line + 4, " ");
}

bool sudo_session_word(int argc, char **argv) {
    static const char *const own[] = {"sudo", "attach", "fg", "bg", "jobs", "cd", "exit"};
    for (unsigned i = 0; i < sizeof(own) / sizeof(own[0]); i++)
        if (!strcmp(argv[0], own[i]))
            return true;
    if (!strcmp(argv[0], "kill")) {             // a job of this shell; by its ID anything is root's to stop
        bool job = argc < 2;
        for (int i = 1; i < argc; i++)          // `kill -9 %1` too
            job |= argv[i][0] == '%';
        return job;
    }
    return !strcmp(argv[0], "logout") && argc < 2;
}

// The same of the line as typed, so that it is said before the password is asked. A word in quotes
// passes here and is refused when the line runs (shell_dispatch()).
static bool session_line(const char *rest, char name[16]) {
    if (!strncmp(rest, "time ", 5))
        rest += 5 + strspn(rest + 5, " ");
    size_t n = strcspn(rest, " |>&");
    if (n >= 16)
        return false;
    snprintf(name, 16, "%.*s", (int)n, rest);
    const char *next = rest + n + strspn(rest + n, " ");
    char first[2] = {*next, '\0'};              // enough of the word after it
    char *argv[] = {name, first, NULL};
    return sudo_session_word(*next && !strchr("|>&", *next) ? 2 : 1, argv);
}

static void vlog(const shell_t *sh, const char *what) {
    char by[160];
    shell_by_as(sh, shell_login_uid(sh), by, sizeof(by));
    log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING, "sudo: %s, by %s", what, by);
}

static void refuse(shell_t *sh, const char *why) {
    shell_eprintf(sh, "sudo: %s\n", why);
    shell_job_failed(sh);
    shell_log_change(sh, "sudo: refused: %s", why);     // a user's share of the log, as their changes
}

// --- the password, remembered for a minute (docs/design/sudo.md §5.5) -----------------------------

#define REMEMBER_US (60ull * 1000000)

static void remember(shell_t *sh) {
    sh->sudo_until_us = shell_now_us() + REMEMBER_US;
    sh->sudo_stamp = sudocheck_stamp();
}

static bool remembered(const shell_t *sh) {
    return shell_now_us() < sh->sudo_until_us && sh->sudo_stamp == sudocheck_stamp();
}

static bool key_may(const shell_t *sh) {
    return sh->io->may_sudo && sh->io->may_sudo(sh);
}

#define KEY_MAY_NOT "this session's key may not: root allows it with 'key add <user>,+sudo'"

// --- the check, a raw-mode job as the console's (login.c): nothing typed meanwhile is kept --------

static bool stopped;            // Ctrl-C: the job ends at its next step (one check runs at a time)

static void on_key(shell_t *sh, int key, void *line) {
    (void)line;
    if (key != 0x03 || stopped)
        return;
    sudocheck_abort();          // it stays counted
    stopped = true;
    shell_printf(sh, "^C\n");
    shell_job_failed(sh);
    vlog(sh, "a password check stopped, counted as wrong");
}

// The line as the log has it: its first two words. What follows can be anything, a password too.
static void log_line(const shell_t *sh, const char *line, bool asked) {
    size_t n = strcspn(line, " ");
    if (line[n])
        n += 1 + strcspn(line + n + 1, " ");
    shell_log_change_as(sh, SHELL_UID_ROOT, "sudo: %.*s%s%s", (int)(n < 60 ? n : 60), line,
                        line[n] || n > 60 ? " ..." : "", asked ? "" : " (password remembered)");
}

void sudo_log_name(const shell_t *sh, const char *name) {
    shell_log_change_as(sh, SHELL_UID_ROOT, "sudo: the pattern in that name gave %.80s", name);
}

static bool check_step(shell_t *sh, void *arg, bool cancel) {
    char *line = arg;
    if (cancel && !stopped) {
        sudocheck_abort();
        vlog(sh, "a password check cut short, counted as wrong");
    }
    if (cancel || stopped) {
        heap_release(HEAP_SHELL, line);
        return false;
    }
    int r = sudocheck_step();
    if (!r) {
        shell_job_ready(sh);
        return true;
    }
    if (r > 0 && key_may(sh)) {
        remember(sh);
        log_line(sh, line, true);
        shell_run_elevated(sh, line);       // once this job has ended
        return false;
    }
    if (r > 0) {
        refuse(sh, KEY_MAY_NOT);
    } else {
        shell_eprintf(sh, "sudo: wrong password\n");
        shell_job_failed(sh);
        vlog(sh, "wrong password");
    }
    heap_release(HEAP_SHELL, line);
    return false;
}

static void on_answer(shell_t *sh, char *answer, void *arg) {
    char *line = arg;
    if (!answer || !*answer) {              // nothing typed: nothing to count
        heap_release(HEAP_SHELL, line);
        shell_job_failed(sh);
        return;
    }
    char buf[SUDOCHECK_WHY_MAX];
    const char *why = key_may(sh) ? sudocheck_begin(answer, buf) : KEY_MAY_NOT;
    for (volatile char *p = answer; *p; p++)
        *p = '\0';
    if (why) {
        heap_release(HEAP_SHELL, line);
        refuse(sh, why);
        return;
    }
    stopped = false;
    shell_run_raw(sh, check_step, on_key, line);
    shell_raw_ctrl_c_first(sh, true);
}

bool sudo_asking(const shell_t *sh) {
    return sh->ask.fn == on_answer || (sh->job.fn && sh->job.key == on_key);
}

// --- the command ----------------------------------------------------------------------------------

bool sudo_typed(shell_t *sh, const char *rest) {
    char name[16], buf[SUDOCHECK_WHY_MAX];
    if (*rest == '-')               // `-k`, and what may have been meant as it
        shell_sudo_forget(sh);
    if (!strcmp(rest, "-k"))
        return false;
    if (!*rest || *rest == '-') {
        shell_eprintf(sh, "usage: sudo <command line>\n"
                          "       sudo -k                 ask for the password again from now on\n");
        shell_job_misused(sh);
        return false;
    }
    if (session_line(rest, name)) {
        shell_eprintf(sh, "sudo: '%s' is the session's own: type it without sudo\n", name);
        shell_job_failed(sh);
        return false;
    }
    if (shell_user_is_root(shell_login_uid(sh)))
        return true;
    bool ask = !remembered(sh);
    const char *why = !key_may(sh) ? KEY_MAY_NOT
                      : sh->io->columns && sh->io->columns(sh->ctx) < 0
                          ? "needs a terminal to ask for the password (ssh -t)"
                      : ask ? sudocheck_refused(buf) : sudocheck_off();
    if (why) {
        shell_sudo_forget(sh);
        refuse(sh, why);
        return false;
    }
    if (!ask) {
        remember(sh);               // a minute from this line's start
        log_line(sh, rest, false);
        return true;
    }
    size_t len = strlen(rest) + 1;
    char *line = heap_alloc(HEAP_SHELL, len);
    if (!line) {
        shell_eprintf(sh, "sudo: out of memory\n");
        shell_job_failed(sh);
        return false;
    }
    memcpy(line, rest, len);
    shell_ask(sh, "Console password: ", true, on_answer, line);
    shell_input_fresh(sh);
    return false;
}

void sudo_command(shell_t *sh, int argc, char **argv) {
    (void)argc, (void)argv;
    shell_eprintf(sh, "sudo: only at the prompt, as the line's first word and not in quotes\n");
    shell_job_failed(sh);
}
