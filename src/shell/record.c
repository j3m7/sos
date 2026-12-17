// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The record of changes (docs/design/users.md §8.4): who made a change that only root may make,
// in one form for every command (shell_log_change(), shell.h).

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "shell/record.h"
#include "shell/shell.h"

void shell_by(const shell_t *sh, char *out, size_t len) {
    if (!sh || !sh->io) {
        snprintf(out, len, "a script");
        return;
    }
    const char *user = sh->user[0] ? sh->user : "a script";
    if (shell_is_console(sh)) {
        snprintf(out, len, "%s on the console", sh->user[0] ? sh->user : "root");
        return;
    }
    char detail[128] = "";
    if (sh->io->identity)
        sh->io->identity(sh, detail, sizeof(detail));
    snprintf(out, len, "%s%s%s", user, detail[0] ? " " : "", detail);
}

void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    char body[LOG_LINE_MAX + 1], by[LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    shell_by(sh, by, sizeof(by));
    record_change(by, "%s", body);
}
