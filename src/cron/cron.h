// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (#673, docs/design/cron.md): the table of up to 16 entries kept in
// /var/conf/cron.tab, the once-a-minute tick, the one task that runs at a time on a
// runner shell with no rights, with its output in the log, the time limit, the crash marker, and the `cron`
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

// Is this shell cron's runner (the shell a task's lines run on, with no user)?
bool cron_is_runner(const shell_t *sh);

// May `sh` run `reboot` or `poweroff`: root, or cron's runner, so that a scheduled restart keeps
// working until a schedule per user gives each entry its own owner (permissions.md §15, step 8).
// Otherwise refuses, naming `what`, and fails the job; false.
bool cron_restart_allowed(shell_t *sh, const char *what);

// A `reboot` from cron's runner (a task's line, or a line of a script it runs) is refused in the
// first CRON_REBOOT_MIN_S after boot, as sos.reboot() is (lua_bridge.h's LUA_REBOOT_MIN_S): an
// entry that reboots, `at boot` above all, can't keep the board in a loop (#769). True to refuse,
// with the seconds up in *up_s; false for any other shell, or once the board has been up long
// enough.
#define CRON_REBOOT_MIN_S 600
bool cron_reboot_refused(const shell_t *sh, unsigned *up_s);

// Every entry of the table on the mounted card switched off ("off" in /var/conf/cron.tab), for
// `sd adopt` (docs/design/permissions.md §6): the card is not adopted yet, so cron has read the
// table without running from it, and root looks at each entry before `cron enable` turns it on.
// Root's entries too: they would run as root. NULL with the number switched off in *count (0 for
// a table with none, or none on), or why: the table couldn't be read or written, or it has lines
// that don't load (kept as they are; they can't be switched off, so root removes them first).
// Then it is as it was. No task runs from a card that isn't adopted, so none is stopped.
const char *cron_switch_all_off(unsigned *count);

// The `cron` command, for shell.c's tables.
extern const shell_cmd_t cron_commands[];

#endif
