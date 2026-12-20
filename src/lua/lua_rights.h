// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_LUA_RIGHTS_H
#define SOS_LUA_RIGHTS_H

// Who may do what to the running script (docs/design/permissions.md §8, §10). Pure C, so the host
// tests run what lua_host.c calls: tests/test_cron.c.

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

// Was a script started by root's schedule or the boot, the two that may call sos.reboot and
// sos.dmesg? Asked of the shell that starts it: none (a Lua task of cron's, /var/lua/autorun.lua)
// or cron's runner (a `lua` line of a task). Every entry is root's for now, so there is no
// credential to ask yet; the answer is kept by name at the script's start (§8, step 8 will take
// it from the entry's owner). A script a user or root starts by hand is not one.
bool lua_started_by_schedule_or_boot(const shell_t *sh);

// May `sh` stop the running script, or see its path and arguments in `lua ps`: whoever started
// it (`starter` is the uid recorded at its start), and root. That one is running, and whose, is
// shown to everyone.
bool lua_may_control(const shell_t *sh, uint16_t starter);

// Whose credential a script that `sh` starts gets (§8): its user's, with root's turned into
// "nobody" (decision 3), and "nobody" for no shell (a Lua task of cron's, the boot script), a
// shell bound to no channel and cron's runner (SHELL_UID_NOBODY). lua_host.c asks it once, at
// the start, and keeps the record files_cred_own() gives for this uid with the job: a `lua -b`
// script outlives its shell. A `lua` line in a script `sh` runs is its shell's like any other.
uint16_t lua_script_uid(const shell_t *sh);

#endif
