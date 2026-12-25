// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The check of a script's memory: see script_mem.h.

#include "script/script_mem.h"

#include <stdio.h>

#include "core/memlimit.h"
#include "script/script_lang.h"
#include "script/script_opts.h"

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
