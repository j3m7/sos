// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The check of a script's memory before it starts, for any language (script_lang_t's `admit`).

#ifndef SOS_SCRIPT_MEM_H
#define SOS_SCRIPT_MEM_H

#include <stddef.h>
#include <stdint.h>

#include "core/core1_mem.h"
#include "script/script_bridge.h"

// A language's `want` with what every script shares with core 0 added (script_bridge.h): the part core 0
// tells it, its own at the end of the block, its stack and the runner's record of it. Nothing where they are statics (SCRIPT_IN_PIECE 0).
core1_mem_want_t script_mem_want(core1_mem_want_t w);
// Where they are in a piece taken for `w`, or for `w` with a longer block.
script_told_t *script_mem_told(const core1_mem_t *mem);
script_own_t *script_mem_own(const core1_mem_t *mem, const core1_mem_want_t *w);

// On core 0's main loop and with core 1's stack taken (core1_stack_take(), core/core1.h): NULL if there's
// room for `want` above heap_reserve() (HEAP_RESERVE, and HEAP_RESERVE more for each TLS connection still
// opening: #914, the user's decision D5), and for `spare` bytes more. Else why not: SCRIPT_START_REFUSED,
// SCRIPT_START_REFUSED_PSRAM, or, when a limit from `least` to below `limit` would fit, the largest that
// would (in a static buffer).
const char *script_mem_admit(const core1_mem_want_t *want, size_t spare, uint32_t limit, size_t least);

#endif
