// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One question at a time (docs/design/users.md §8.1): the commands that keep one question's state
// in one place (`secret add`, `tls roots add`, ...) ask whether another shell has a question of
// theirs open, and refuse, saying who has it. Pure C over the shells' own list (shell_nth()), so
// the host tests run the same functions the commands call.

#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "shell/shell.h"

// A question may be taken over after this long, so that no terminal holds a command for ever: a
// root shell's by another root shell, once nobody has typed at it for the time (users.md §8.1); an
// ordinary user's by anyone who asks for the same thing, once its flow has been open for the time,
// typed at or not (permissions.md §9).
#define QUESTION_US (5ull * 60 * 1000000)

void shell_who(const shell_t *sh, char *out, size_t len) {
    if (sh->io && sh->io->console)
        snprintf(out, len, "console");
    else if (shell_login_user(sh)[0] && sh->slot)
        snprintf(out, len, "%s/%u", shell_login_user(sh), (unsigned)sh->slot);
    else if (shell_login_user(sh)[0])
        snprintf(out, len, "%s", shell_login_user(sh));
    else
        snprintf(out, len, "a script");
}

static shell_t *find_holder(const shell_answer_fn *fns, unsigned n, shell_answer_fn *which) {
    for (unsigned i = 0; i < SHELL_MAX_SHELLS; i++) {
        shell_t *other = shell_nth(i);
        if (!other)
            break;
        for (unsigned k = 0; k < n; k++)
            if (shell_question_pending(other, fns[k])) {
                *which = fns[k];
                return other;
            }
    }
    return NULL;
}

const shell_t *shell_question_holder(const shell_answer_fn *fns, unsigned n) {
    shell_answer_fn which;
    return find_holder(fns, n, &which);
}

bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    shell_answer_fn which;
    shell_t *held = find_holder(fns, n, &which);
    if (!held) {
        snprintf(sh->question_cmd, sizeof(sh->question_cmd), "%s", cmd);   // it asks now
        return false;
    }
    char who[SHELL_USER_MAX + 8];
    shell_who(held, who, sizeof(who));
    // Another shell's question whose 5 minutes are over (QUESTION_US): taken over. The holder's
    // callback hears NULL (as at Ctrl-C), its terminal is told in one line, and this
    // command goes on to ask its own (not the console's idle lock: that is a different clock).
    const bool roots = shell_question_is_root(held, which);
    // A command of a pipeline's, a script's or `watch`'s can't ask: it leaves another's question
    // alone.
    const bool can_ask = !sh->io->unattended && !sh->job.chain && !sh->job.route &&
                         sh->job.pipe.sink != PIPE_SINK_CAPTURE;
    if (held != sh && (shell_is_root(sh) || !roots) && can_ask) {
        uint64_t since = roots ? held->last_input_us : shell_question_started_us(held, which);
        uint64_t age = shell_now_us() - since;
        const char *how = roots ? "idle" : "open";
        if (age >= QUESTION_US) {
            char me[SHELL_USER_MAX + 8], note[160];
            // The question's own command, which is not always the taker's: `wifi set` and `wifi
            // add` share one (the holder's, as it was typed there).
            const char *theirs = held->question_cmd[0] ? held->question_cmd : cmd;
            shell_who(sh, me, sizeof(me));
            snprintf(note, sizeof(note), "%s took over '%s': %s for 5 minutes; "
                     "its question is dropped", me, theirs,
                     roots ? "nothing typed here" : "it was open");
            if (shell_question_cancel(held, which, note)) {
                shell_eprintf(sh, "%s: took over the question of %s (%s for 5 minutes)\n", cmd,
                             who, how);
                // The record of a change, as the other root actions are: it names who took it
                // with their key and address (shell_log_change()), and the question's command.
                shell_log_change(sh, "%s: the question of %s, %s for 5 minutes, taken over%s%s%s",
                                 theirs, who, how, strcmp(theirs, cmd) ? " (by `" : "",
                                 strcmp(theirs, cmd) ? cmd : "", strcmp(theirs, cmd) ? "`)" : "");
                return shell_question_taken(sh, cmd, fns, n);   // (none is left, as a rule)
            }
        } else {
            unsigned left = (unsigned)((QUESTION_US - age + 999999) / 1000000);
            shell_eprintf(sh, "%s: busy: %s has a question open: try again when it is answered "
                              "(or taken over: in %u:%02u it has been %s for 5 minutes)\n",
                          cmd, who, left / 60, left % 60, how);
            shell_job_failed(sh);
            return true;
        }
    }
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
            foreground = foreground || shell_question_shown(sh, fns[k]);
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
