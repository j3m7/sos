// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What core 1's runner looks at for a script, with privilege: see script_runner.h. It finds the script's
// memory through the runner's record of it. A script can make script_me point anywhere, so this file
// must not name it, nor one of the names that go through it (script_bridge.h).

#include "script/script_runner.h"

#include "script/script_bridge.h"

uint32_t script_line_sent(const core1_mem_t *mem, bool *leave) {
    const script_told_t *told = (const void *)mem->told;
    *leave = told->job.repl_quit;
    return told->job.repl_seq;
}

const volatile uint32_t *script_answered(const core1_mem_t *mem) {
    const script_told_t *told = (const void *)mem->told;
    return &told->ans.seq;
}

const volatile uint32_t *script_taken(const core1_mem_t *mem) {
    const script_told_t *told = (const void *)mem->told;
    return &told->out_tail;
}
