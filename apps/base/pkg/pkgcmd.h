// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pkg`: packages installed, updated, removed and listed (docs/design/packages.md §5, §6), in steps, as a job of the firmware's shell
// has them: host.c runs them one after another.

#ifndef SOS_PKGCMD_H
#define SOS_PKGCMD_H

#include "shell/shell.h"

// The command: runv of the first entry.
extern const shell_cmd_t pkg_commands[];

#endif
