// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (#673, docs/design/cron.md): the table of up to 16 entries kept in
// /var/conf/cron.tab, the once-a-minute tick, the one task that runs at a time on a non-admin
// runner shell with its output in the log, the time limit, the crash marker, and the `cron`
// command. The schedule maths is cron_sched.h; what it needs from the board is cron_port.h.
#ifndef SOS_CRON_H
#define SOS_CRON_H

#include <stdbool.h>

#include "shell/shell.h"

// The main loop, every pass: loads the table once a card is mounted (again when it changes),
// checks the crash marker once, ticks on each new minute and steps the running task.
void cron_poll(void);

// A task runs now (tests, `cron status`).
bool cron_task_running(void);

// End the running task and free everything cron holds (tests).
void cron_reset(void);

// The `cron` command, for shell.c's tables.
extern const shell_cmd_t cron_commands[];

#endif
