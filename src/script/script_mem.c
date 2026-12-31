// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The check of a script's memory: see script_mem.h.

#include "script/script_mem.h"

#include <stdio.h>

#include "core/core1_user.h"
#include "core/memlimit.h"
#include "script/script_lang.h"
#include "script/script_opts.h"

#if SCRIPT_IN_PIECE
core1_mem_want_t script_mem_want(core1_mem_want_t w) {
    w.priv = core1_user_priv();
    w.told = sizeof(script_told_t);
    w.stack = CORE1_STACK;
    w.block = ((w.block + 7) & ~(size_t)7) + sizeof(script_own_t);
    if (!w.arena || w.pool != HEAP_POOL_PSRAM || core1_mem_fits(&w, SCRIPT_STACK_SPARE, NULL) != CORE1_MEM_NO_SRAM)
        return w;
    // Short of SRAM. A large arena may leave no room in PSRAM for the stack: then it is in SRAM after all, if it can be.
    bool sram = core1_mem_fits(&w, 0, NULL) != CORE1_MEM_NO_SRAM;
    w.stack_psram = true;
    if (sram && core1_mem_fits(&w, 0, NULL) == CORE1_MEM_NO_PSRAM)
        w.stack_psram = false;
    return w;
}

bool script_mem_slow_stack(const core1_mem_t *mem) {
    return mem->stack && mem->arena && mem->stack + mem->stack_len == mem->arena;
}

const char *script_mem_no_fast_stack(core1_mem_want_t want) {
    want.stack_psram = false;
    if (core1_mem_fits(&want, SCRIPT_STACK_SPARE, NULL) != CORE1_MEM_NO_SRAM)
        return NULL;                            // and script_mem_want() decides the same
    size_t room, need = core1_mem_sram(&want, SCRIPT_STACK_SPARE, &room);
    static char why[96];
    snprintf(why, sizeof(why), "no fast stack (-f): %u KB of SRAM needed in one piece, %u KB free beside the reserve",
             (unsigned)((need + 1023) / 1024), (unsigned)(room / 1024));
    return why;
}

script_told_t *script_mem_told(const core1_mem_t *mem) {
    return (script_told_t *)(void *)mem->told;
}

script_own_t *script_mem_own(const core1_mem_t *mem, const core1_mem_want_t *w) {
    return (script_own_t *)(void *)(mem->block + w->block - sizeof(script_own_t));
}
#else
core1_mem_want_t script_mem_want(core1_mem_want_t w) {
    return w;
}

bool script_mem_slow_stack(const core1_mem_t *mem) {
    (void)mem;
    return false;
}

const char *script_mem_no_fast_stack(core1_mem_want_t want) {
    (void)want;
    return NULL;                                // no stack is slow here
}

script_told_t *script_mem_told(const core1_mem_t *mem) {
    (void)mem;
    return &script_told_static;
}

script_own_t *script_mem_own(const core1_mem_t *mem, const core1_mem_want_t *w) {
    (void)mem, (void)w;
    return &script_own_static;
}
#endif

const char *script_mem_admit(const core1_mem_want_t *want, size_t spare, uint32_t limit, size_t least) {
    size_t most;
    core1_mem_fit_t fit = core1_mem_fits(want, spare, &most);
    if (fit == CORE1_MEM_FITS)
        return NULL;
    most &= ~(size_t)1023;                      // said in whole KB
    if (most > MEMLIMIT_LUA_MAX)
        most = MEMLIMIT_LUA_MAX;
    if (most >= least && most < limit) {
        static char why[96];
        char asked[24];
        snprintf(why, sizeof(why), "not enough free %s for a script of %s (-m %luK would fit)",
                 fit == CORE1_MEM_NO_PSRAM ? "PSRAM" : "memory",
                 script_opts_size_text(limit, asked, sizeof(asked)), (unsigned long)(most / 1024));
        return why;
    }
    return fit == CORE1_MEM_NO_PSRAM ? SCRIPT_START_REFUSED_PSRAM : SCRIPT_START_REFUSED;
}
