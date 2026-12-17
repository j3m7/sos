// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One question at a time (docs/design/users.md §8.1): the commands that keep one question's state
// in one place (`mail add`, `tls roots add`, ...) ask whether another shell has a question of
// theirs open, and refuse, saying who has it. Pure C over the shells' own list (shell_nth()), so
// the host tests run the same functions the commands call.

#include <stdio.h>

#include "shell/shell.h"

void shell_who(const shell_t *sh, char *out, size_t len) {
    if (sh->io && sh->io->console)
        snprintf(out, len, "console");
    else if (sh->user[0] && sh->slot)
        snprintf(out, len, "%s/%u", sh->user, (unsigned)sh->slot);
    else if (sh->user[0])
        snprintf(out, len, "%s", sh->user);
    else
        snprintf(out, len, "a script");
}

const shell_t *shell_question_holder(const shell_answer_fn *fns, unsigned n) {
    for (unsigned i = 0; i < SHELL_MAX_SHELLS; i++) {
        const shell_t *other = shell_nth(i);
        if (!other)
            break;
        for (unsigned k = 0; k < n; k++)
            if (shell_question_pending(other, fns[k]))
                return other;
    }
    return NULL;
}

bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    const shell_t *held = shell_question_holder(fns, n);
    if (!held)
        return false;
    char who[SHELL_USER_MAX + 8];
    shell_who(held, who, sizeof(who));
    if (held == sh) {
        // This shell can hold the question itself in two ways, and the message must be true in
        // each. (1) A stopped background job of its own is waiting on it, and the user typed the
        // command again at the prompt: `fg` answers it. (2) The foreground question is on screen
        // and a background job of this shell, started before it, reaches the same flow's ask point
        // (the check in `tls roots add`, which two jobs can be in flight for): the answer to the
        // question shown comes first. A command typed at the prompt cannot meet (2), since the
        // prompt is the question.
        bool foreground = false;
        for (unsigned k = 0; k < n; k++)
            foreground = foreground || sh->ask.fn == fns[k];
        if (foreground)
            shell_eprintf(sh, "%s: busy: a question of this shell's is open: answer it first\n",
                          cmd);
        else
            shell_eprintf(sh, "%s: busy: a question of this shell's is open in a stopped job: "
                              "'fg' answers it\n", cmd);
    } else
        shell_eprintf(sh, "%s: busy: %s has a question open: try again when it is answered\n",
                      cmd, who);
    shell_job_failed(sh);
    return true;
}
