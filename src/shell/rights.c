// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a command that needs rights says to a shell without them (shell.h, docs/design/users.md
// §6.1). Pure C over shell_is_root() and shell_is_console(), so the host tests run the same
// functions the commands call.

#include "shell/shell.h"

// Configuration changes need a root shell, and for now only the console is one. (The multi-step
// flows that keep their state in statics refuse a second asker: question.c.)
bool shell_require_root(shell_t *sh) {
    if (shell_is_root(sh))
        return true;
    shell_eprintf(sh, "configuration can only be changed on the serial console\n");
    shell_job_failed(sh);
    return false;
}

// The same refusal for what stays on the console whoever the user is (users.md §8.2).
bool shell_require_console(shell_t *sh) {
    if (shell_is_console(sh))
        return true;
    shell_eprintf(sh, "configuration can only be changed on the serial console\n");
    shell_job_failed(sh);
    return false;
}
