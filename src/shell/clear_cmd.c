// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clear` (see clear_cmd.h, man/clear.txt).

#include "shell/clear_cmd.h"

void clear_command(shell_t *sh, char *args) {
    if (args) {
        shell_eprintf(sh, "usage: clear\n");
        shell_job_misused(sh);
        return;
    }
    if (shell_has_terminal(sh))
        shell_term_ctl(sh, CLEAR_SEQ);
}
