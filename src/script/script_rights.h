// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SCRIPT_RIGHTS_H
#define SOS_SCRIPT_RIGHTS_H

// Who may do what to the running script (docs/design/permissions.md §8, §10). Pure C, so the host
// tests run what script_host.c calls: tests/test_cron.c.

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

// Was a script started by root's schedule or the boot, the two that may call sos.reboot and
// sos.dmesg? Asked of the shell that starts it: none (the boot's /var/lua/autorun.lua; a Lua task
// of cron's is told apart by its entry's user, script_host_start_bg()) or cron's runner for an entry
// of root's (a `lua` line of a task): a user's entry runs on a runner that has that user, and
// gets neither (§8, §8.1). A script a user or root starts by hand is not one.
bool script_started_by_schedule_or_boot(const shell_t *sh);

// May `sh` stop the running script, or see its path and arguments in `ps`: whoever started
// it (`starter` is the uid recorded at its start), and root. That one is running, its name, and
// whose it is, are shown to everyone.
bool script_may_control(const shell_t *sh, uint16_t starter);

// Whose credential a script that `sh` starts gets (§8): its user's, with root's turned into
// "nobody" (decision 3), and "nobody" for no shell (a Lua task of cron's, the boot script), a
// shell bound to no channel and cron's runner (SHELL_UID_NOBODY). script_host.c asks it once, at
// the start, and keeps the record files_cred_own() gives for this uid with the job: a `lua -b`
// script outlives its shell. A `lua` line in a script `sh` runs is its shell's like any other.
uint16_t script_uid(const shell_t *sh);
// The same for a starter known only by its uid (a Lua task of cron's): root's turned into "nobody".
uint16_t script_uid_of(uint16_t uid);

// Whose credential a native program that `sh` starts gets: its user's, root's too, as on Linux (native.md §10).
// "Nobody" for no shell and one bound to no channel, as above.
uint16_t program_uid(const shell_t *sh);

// Whose credential the gate of Lua (/sys/bin/lua, docs/design/groups.md §5) is tested with: the
// STARTER's, never the script's. `sh`: the shell that starts the script, its user's whatever the
// channel (root's over SSH too), or "nobody" for a shell bound to no channel; none, for a task of
// cron's or the boot: `bg_uid` is the entry's user, or SHELL_UID_NOBODY for root's schedule and
// the boot script, which are root's. A script never gets root's by this: it is a starter's
// credential only (script_uid() says what the script itself runs as).
uint16_t script_gate_uid(const shell_t *sh, uint16_t bg_uid);

#endif
