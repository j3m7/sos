// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script as core 1's runner sees it (core/core1_user.h): functions that run with privilege and read only
// what the script can't write.

#ifndef SOS_SCRIPT_RUNNER_H
#define SOS_SCRIPT_RUNNER_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1_mem.h"

// For a kind's `line` (core/core1.h): the number of the last line core 0 sent to the prompt, and
// whether the prompt is to be left.
uint32_t script_line_sent(const core1_mem_t *mem, bool *leave);
// ... its `answered` and its `taken`.
const volatile uint32_t *script_answered(const core1_mem_t *mem);
const volatile uint32_t *script_taken(const core1_mem_t *mem);

#endif
