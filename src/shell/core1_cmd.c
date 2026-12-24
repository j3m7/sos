// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/core1_cmd.h"

#include <string.h>

#include "core/core1.h"
#ifdef SOS_BOX_TEST
#include "native/box.h"
#endif

void core1_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_BOX_TEST
    if (argc > 1 && !strcmp(argv[1], "box")) {
        box_command(sh, argc - 2, argv + 2);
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
