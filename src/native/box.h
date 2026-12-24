// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY, Plus 2 W: `core1 box [<program>]` runs a small program unprivileged on core 1
// (docs/design/native.md §4; §9, phase 2) and says whether it ended as it must
// (box_progs.c). With no name it lists them; `core1
// box check` shows the chip's settings that keep Non-secure code from flash and OTP.

#ifndef SOS_BOX_H
#define SOS_BOX_H

#include "shell/shell.h"

void box_command(shell_t *sh, int argc, char **argv);

#endif
