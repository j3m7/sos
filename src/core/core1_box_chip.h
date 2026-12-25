// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The chip's own locks behind the box (docs/design/native.md §4), looked at before every program. Core 0.

#ifndef SOS_CORE1_BOX_CHIP_H
#define SOS_CORE1_BOX_CHIP_H

#include <stdbool.h>

#include "shell/shell.h"

// Whether they are as the box needs them. With `sh`, each is shown there.
bool box_chip_ok(shell_t *sh);

#endif
