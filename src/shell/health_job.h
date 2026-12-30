// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `health run` and `health full` as a shell job: the checks of core/health.h, a row for each as it
// finishes.

#ifndef SOS_HEALTH_JOB_H
#define SOS_HEALTH_JOB_H

#include "core/health.h"
#include "shell/shell.h"

// Start it, or say why not. name: only that check (health_job_start()).
void health_job_run(shell_t *sh, health_job_kind_t kind, const char *name);
// One check's row, as `health` shows it.
void health_job_row(shell_t *sh, unsigned index);

#endif
