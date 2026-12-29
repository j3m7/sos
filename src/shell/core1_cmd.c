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

#if defined(CORE1_USER) && defined(SOS_BOX_TEST)
// Test builds: `core1 user`, what the last task without privilege cost; `core1 user <program>`, a
// test program in that box (native/box_user.h); `core1 user list`, their names.
static void user_command(shell_t *sh, int argc, char **argv) {
    if (argc == 1 && !strcmp(argv[0], "list")) {
        box_user_list(sh);
        return;
    }
    if (argc == 1 && box_user_command(sh, argv[0]))
        return;
    if (argc) {
        shell_eprintf(sh, "usage: core1 user [list|<program>]\n");
        shell_job_failed(sh);
        return;
    }
    const core1_user_stats_t *s = core1_user_stats();
    shell_printf(sh, "the last task without privilege: %lu calls, %lu ticks and %lu skipped, its arena cleared in %lu us, "
                     "%lu of %u bytes of the privileged stack\n",
                 (unsigned long)s->calls, (unsigned long)s->ticks, (unsigned long)s->ticks_skipped,
                 (unsigned long)s->clear_us, (unsigned long)s->stack_priv, (unsigned)CORE1_STACK_PRIV);
}
#endif

void core1_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_BOX_TEST
    if (argc > 1 && !strcmp(argv[1], "box")) {
        box_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
#if defined(CORE1_USER) && defined(SOS_BOX_TEST)
    if (argc > 1 && !strcmp(argv[1], "user")) {
        user_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
#ifdef SOS_TEST_COMMANDS
    if (argc == 2 && !strcmp(argv[1], "resets")) {
        unsigned no_limit, n = core1_resets(&no_limit);
        shell_printf(sh, "core 1 was reset %u times since boot, parking left out; %u tasks began without a stack limit\n", n,
                     no_limit);
        return;
    }
#endif
    bool stop = (argc == 2 || argc == 3) && !strcmp(argv[1], "stop");
    unsigned nth = argc == 3 && argv[2][0] >= '1' && argv[2][0] <= '9' && !argv[2][1] ? (unsigned)(argv[2][0] - '0') : 0;
    if ((argc > 1 && !stop) || (argc == 3 && !nth)) {
        shell_eprintf(sh, "usage: core1 [stop [<number>]]\n");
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
    } else if (nth && kind->stop_nth) {
        kind->stop_nth(sh, nth);
    } else if (nth > 1) {
        shell_eprintf(sh, "core1 stop: core 1 runs one task, there is no number %u\n", nth);
        shell_job_failed(sh);
    } else if (kind->stop) {
        kind->stop(sh);
    } else {
        shell_eprintf(sh, "core1 stop: %s can't be stopped\n", kind->name);
        shell_job_failed(sh);
    }
}
