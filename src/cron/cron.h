// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (#673, docs/design/cron.md): the table of up to 16 entries kept in
// /var/conf/cron.tab, each its user's (root's by default), the once-a-minute tick, the one task
// that runs at a time on a runner shell that is its entry's user, with its output in the log, the time limit, the crash marker, and the `cron`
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

// Is this shell cron's runner (the shell a task's lines run on)? It has its entry's user
// (docs/design/permissions.md §8.1): root for an entry of root's, so "is the runner" says nothing
// about rights, only that no one is typing.
bool cron_is_runner(const shell_t *sh);

// A user is no longer one (`user del`, `config reset`): their entries are removed and saved, and
// the task running for them is stopped. uid CRON_ALL_USERS is every user that isn't root. Returns
// the entries removed; *stopped says whether a task was running for them.
#define CRON_ALL_USERS 0xffffu
unsigned cron_user_removed(uint16_t uid, bool *stopped);

// Root's schedule runs no program and no `sh` script that someone else can change, a script's own lines included:
// true if `sh` is its runner and `path` (resolved) is such a file. The log has said so then, once a run, and the
// entry's list says it.
bool cron_refuses(const shell_t *sh, const char *path);

// May `sh` run `reboot` or `poweroff`: root (a root entry's runner is root's). Otherwise refuses,
// naming `what`, and fails the job; false.
bool cron_restart_allowed(shell_t *sh, const char *what);

// A `reboot` from cron's runner (a task's line, or a line of a script it runs) is refused in the
// first CRON_REBOOT_MIN_S after boot, as sos.reboot() is (script_bridge.h's SCRIPT_REBOOT_MIN_S): an
// entry that reboots, `at boot` above all, can't keep the board in a loop (#769). True to refuse,
// with the seconds up in *up_s; false for any other shell, or once the board has been up long
// enough.
#define CRON_REBOOT_MIN_S 600
bool cron_reboot_refused(const shell_t *sh, unsigned *up_s);

// `sd adopt` (docs/design/permissions.md §6, §8.1): every entry of root's on the mounted card
// switched off ("off" in /var/conf/cron.tab), and every entry that isn't root's removed. The card
// is not adopted yet, so cron has read the table without running from it; the uids in it are the
// card's, which the users here may not be, and root's entries would now run as root, so root looks
// at each before `cron enable` turns it on. NULL with the number of root's switched off in *count
// and of users' removed in *removed (0 for a table with none, or none on), or why: the table
// couldn't be read or written, or it has lines that don't load (kept as they are; they can't be
// switched off, so root removes them first). Then it is as it was. No task runs from a card that
// isn't adopted, so none is stopped.
const char *cron_switch_all_off(unsigned *count, unsigned *removed);

// The `cron` command, for shell.c's tables.
extern const shell_cmd_t cron_commands[];

#endif
