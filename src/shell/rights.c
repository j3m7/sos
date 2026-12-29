// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a command says when it is refused: to a shell without the rights (shell.h,
// docs/design/users.md §6.1, §12), or for a setting that can't be saved. Pure C over
// shell_is_root() and shell_is_console(), so the host tests run the same functions the commands
// call.
//
// A refusal says what would work: for what needs root, a login as root or the console; for what
// only the console may do (§8.2), the console, whoever the user is.

#include <stdio.h>

#include "shell/shell.h"

#define NEEDS_ROOT "needs root: log in as root (ssh root@<host>) or use the serial console"
#define NEEDS_SUDO "needs root: type it again with sudo in front, or log in as root (ssh root@<host>)"
#define NEEDS_CONSOLE "only on the serial console (not over SSH, root or not)"

void shell_refuse_root(shell_t *sh, const char *what) {
    const char *how = sh->io && sh->io->may_sudo && sh->io->may_sudo(sh) ? NEEDS_SUDO : NEEDS_ROOT;
    shell_eprintf(sh, "%s%s %s\n", what ? what : "this", what ? ":" : "", how);
    shell_job_failed(sh);
}

void shell_refuse_console(shell_t *sh, const char *what) {
    if (what)
        shell_eprintf(sh, "%s: " NEEDS_CONSOLE "\n", what);
    else
        shell_eprintf(sh, "this works " NEEDS_CONSOLE "\n");
    shell_job_failed(sh);
}

// Configuration changes need a root shell: the console's, or a login as root over SSH. (The
// multi-step flows that keep their state in statics refuse a second asker: question.c.)
bool shell_require_root(shell_t *sh) {
    if (shell_is_root(sh))
        return true;
    shell_refuse_root(sh, NULL);
    return false;
}

// The same refusal for what stays on the console whoever the user is (users.md §8.2).
bool shell_require_console(shell_t *sh) {
    if (shell_is_console(sh))
        return true;
    shell_refuse_console(sh, NULL);
    return false;
}

// --- a change that couldn't be saved (core/settings.h) ----------------------------------------------

// A change that wasn't made fails the command (#477): a script checks the status.
bool shell_change_failed(shell_t *sh, const char *why) {
    if (!why)
        return false;
    shell_eprintf(sh, "not changed: %s\n", why);
    shell_job_failed(sh);
    return true;
}

bool shell_taken_away(shell_t *sh, const char *why, bool held) {
    if (!held)
        return !shell_change_failed(sh, why);
    shell_eprintf(sh, "not saved: %s\ndone, but only until a restart brings it back\n", why);
    shell_job_failed(sh);
    return true;
}
