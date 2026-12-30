// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/health_job.h"

#include "pico/time.h"

#define STEP_US     20000               // work per job step, as files.c's STEP_US
#define ROOM        256                 // output room wanted before a step (a result line)

static uint64_t t0;

void health_job_row(shell_t *sh, unsigned index) {
    char row[HEALTH_ROW_MAX];
    health_format_row(row, sizeof(row), index);
    shell_printf(sh, "%s\n", row);
}

static void finished(unsigned index, void *arg) {
    health_job_row(arg, index);
}

static bool step(shell_t *sh, void *arg, bool cancel) {
    bool ours = health_job_is((uint32_t)(uintptr_t)arg);
    if (cancel) {
        if (ours)
            health_job_step(0, true);
        shell_eprintf(sh, "stopped\n");
        return false;
    }
    if (!ours) {                        // held for a minute, by Ctrl-Z or a terminal that didn't read
        shell_eprintf(sh, "health: the run was held for a minute and has ended; run it again\n");
        shell_job_failed(sh);
        return false;
    }
    if (!shell_job_room(sh, ROOM))
        return true;                    // wait for the terminal to take the lines so far
    if (health_job_step(STEP_US, false))
        return true;
    shell_printf(sh, "done in %u ms\n", (unsigned)((time_us_64() - t0) / 1000));
    return false;
}

void health_job_run(shell_t *sh, health_job_kind_t kind, const char *name) {
    const char *err = health_job_start(kind, name, finished, sh);
    if (err) {
        shell_eprintf(sh, "%s\n", err);
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "health: %s asked%s%.40s", kind == HEALTH_JOB_FULL ? "full run" : "run",
                     name ? " " : "", name ? name : "");
    t0 = time_us_64();
    char row[HEALTH_ROW_MAX];
    health_format_header(row, sizeof(row));
    shell_printf(sh, "%s\n", row);
    shell_run_job(sh, step, (void *)(uintptr_t)health_job_id());
}
