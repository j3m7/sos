// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/core1_cmd.h"

#include <string.h>

#include "core/core1.h"
#include "core/core1_user.h"
#ifdef SOS_BOX_TEST
#include "native/box.h"
#include "native/box_user.h"
#endif

#ifdef CORE1_USER
// Test builds: `core1 user [on|off]`, whether a kind that can runs its entry without privilege, and
// what the last such task cost; `core1 user <program>`, a test program in that box (native/box_user.h),
// `core1 user list` their names.
static void user_command(shell_t *sh, int argc, char **argv) {
    if (argc == 1 && !strcmp(argv[0], "list")) {
        box_user_list(sh);
        return;
    }
    if (argc == 1 && (!strcmp(argv[0], "on") || !strcmp(argv[0], "off"))) {
        if (!shell_is_root(sh)) {       // it decides for everybody's next script
            shell_eprintf(sh, "core1 user: only root may switch it\n");
            shell_job_failed(sh);
            return;
        }
        core1_user_set(argv[0][1] == 'n');
    } else if (argc == 1 && box_user_command(sh, argv[0])) {
        return;
    } else if (argc) {
        shell_eprintf(sh, "usage: core1 user [on|off|list|<program>]\n");
        shell_job_failed(sh);
        return;
    }
    const core1_user_stats_t *s = core1_user_stats();
    shell_printf(sh, "without privilege: %s (for the next task)\n", core1_user_on() ? "on" : "off");
    shell_printf(sh, "the last such task: %lu calls, its arena cleared in %lu us, %lu of %u bytes of the "
                     "privileged stack\n",
                 (unsigned long)s->calls, (unsigned long)s->clear_us, (unsigned long)s->stack_priv,
                 (unsigned)CORE1_STACK_PRIV);
}
#endif

void core1_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_BOX_TEST
    if (argc > 1 && !strcmp(argv[1], "box")) {
        box_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
#ifdef CORE1_USER
    if (argc > 1 && !strcmp(argv[1], "user")) {
        user_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
    bool stop = argc == 2 && !strcmp(argv[1], "stop");
    if (argc > 1 && !stop) {
        shell_eprintf(sh, "usage: core1 [stop]\n");
        shell_job_failed(sh);
        return;
    }
    const core1_kind_t *kind = core1_kind();
    if (!kind) {
        if (stop) {
            shell_eprintf(sh, "core1 stop: nothing is running on core 1\n");
            shell_job_failed(sh);
        } else {
            shell_printf(sh, "nothing is running on core 1\n");
        }
    } else if (!stop) {
        if (kind->show)
            kind->show(sh);
        else
            shell_printf(sh, "%s: running for %lu s\n", kind->name,
                         (unsigned long)core1_task_seconds());
    } else if (kind->stop) {
        kind->stop(sh);
    } else {
        shell_eprintf(sh, "core1 stop: %s can't be stopped\n", kind->name);
        shell_job_failed(sh);
    }
}
