// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The record of changes (docs/design/users.md §8.4): who made a change that only root may make,
// in one form for every command (shell_log_change(), shell.h).

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "shell/record.h"
#include "shell/shell.h"

void shell_by(const shell_t *sh, char *out, size_t len) {
    if (!sh || !sh->io) {
        snprintf(out, len, "a script");
        return;
    }
    const char *user = shell_login_user(sh)[0] ? shell_login_user(sh) : "a script";
    if (shell_is_console(sh)) {
        snprintf(out, len, "%s on the console", shell_login_user(sh)[0] ? shell_login_user(sh) : "root");
        return;
    }
    char detail[128] = "";
    if (sh->io->identity)
        sh->io->identity(sh, detail, sizeof(detail));
    snprintf(out, len, "%s%s%s", user, detail[0] ? " " : "", detail);
}

// An ordinary user's own changes (cron, mail) have a limit for each user (log_spare_t), so that
// they don't take the place of the others in the log's files. A user made after the table is full
// gets the place of one that has used least of it. False: this one isn't written.
static bool users_line(const shell_t *sh, const char *by) {
    static struct { uint16_t uid; log_spare_t spare; } users[CONFIG_MAX_USERS];
    if (!sh || !sh->io || shell_user_is_root(shell_uid(sh)) || shell_uid(sh) == SHELL_UID_NOBODY)
        return true;                        // NOBODY: root's schedule and scripts
    unsigned at = 0;
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        if (users[i].uid == shell_uid(sh)) {
            at = i;
            break;
        }
        // A free place (uid 0 is root, who has none), else the least used one.
        if (users[at].uid && (!users[i].uid || users[i].spare.used < users[at].spare.used))
            at = i;
    }
    if (users[at].uid != shell_uid(sh)) {
        users[at].uid = shell_uid(sh);
        memset(&users[at].spare, 0, sizeof(users[at].spare));
    }
    unsigned left_out;
    if (!log_spare_take(&users[at].spare, shell_now_us(), &left_out)) {
        if (left_out)
            record_change(by, "many changes: most are left out here from now on");
        return false;
    }
    if (left_out)
        record_change(by, "%u changes were left out before this", left_out);
    return true;
}

void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    char body[LOG_LINE_MAX + 1], by[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    shell_by(sh, by, sizeof(by));
    if (users_line(sh, by))
        record_change(by, "%s", body);
}
