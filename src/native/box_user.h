// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY, Plus 2 W: `core1 user <program>` runs a small program as a script's interpreter
// runs, without privilege under the table of core/core1_user.h (docs/design/script-box.md §3), and
// says whether it ended as it must. With no name it shows the switch and lists them. The programs are
// `core1 box`'s where the two boxes agree (box_progs.c), and a few of this box's own.

#ifndef SOS_BOX_USER_H
#define SOS_BOX_USER_H

#include "shell/shell.h"

// False: `name` is none of them.
bool box_user_command(shell_t *sh, const char *name);
void box_user_list(shell_t *sh);

#endif
