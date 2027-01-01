// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SCRIPT_RIGHTS_H
#define SOS_SCRIPT_RIGHTS_H

// Who may do what to a running script, and whose rights it has (docs/design/permissions.md §8, §10). Pure C, so the host
// tests run what script_host.c calls: tests/test_cron.c.

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

// May `sh` stop the running script, or see its path and arguments in `ps`: whoever started
// it (`starter` is the uid recorded at its start), and root. That one is running, its name, and
// whose it is, are shown to everyone.
bool script_may_control(const shell_t *sh, uint16_t starter);

// Whose credential a script or a native program that `sh` starts gets, and whom the gate of its language is tested
// for: the shell's user, root too, as on Linux (permissions.md §8). "Nobody" for no shell and for one bound to no
// channel. Asked once, at the start: a `lua -b` script outlives its shell. (What the boot and the schedule start has no
// shell: script_host.h, script_by_t.)
uint16_t program_uid(const shell_t *sh);

#endif
