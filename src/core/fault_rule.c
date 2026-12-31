// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A fault in words: see fault_rule.h.

#include "core/fault_rule.h"

#include <stdio.h>

const char *fault_what(uint32_t cfsr) {
    return cfsr & CFSR_STKOF ? "stack overflow"
         : cfsr & CFSR_UNDEFINSTR ? "undefined instruction"
         : cfsr & CFSR_DIVBYZERO ? "division by zero"
         : cfsr & (CFSR_BUS | CFSR_MEM) ? "bad memory access" : "fault";
}

const char *fault_what_reset(uint32_t cfsr) {
    return cfsr & CFSR_STKOF ? fault_what(cfsr)
         : cfsr & CFSR_IACCVIOL ? "ran data as code"
         : cfsr & CFSR_DACCVIOL ? "access to protected memory" : fault_what(cfsr);
}

void fault_describe_rcp(uint32_t pc0, uint32_t pc1, char *out, size_t cap) {
    char at[2][12] = {"?", "?"};
    if (pc0)
        snprintf(at[0], sizeof(at[0]), "0x%08lx", (unsigned long)pc0);
    if (pc1)
        snprintf(at[1], sizeof(at[1]), "0x%08lx", (unsigned long)pc1);
    snprintf(out, cap, "redundancy coprocessor fault (RCP/NMI), core 0 at %s, core 1 at %s", at[0], at[1]);
}

void fault_describe(const fault_info_t *f, const char *panic, char *out, size_t cap) {
    if (!cap)
        return;
    if (f->trap == FAULT_TRAP_PANIC) {
        snprintf(out, cap, "panic at 0x%08lx: %.60s", (unsigned long)f->trap_at,
                 panic ? panic : "(no message)");
        for (char *p = out; *p; p++)
            if ((unsigned char)*p < 0x20)
                *p = ' ';
        return;
    }
    if (f->trap == FAULT_TRAP_STACK) {
        snprintf(out, cap, "stack smashing detected at 0x%08lx", (unsigned long)f->trap_at);
        return;
    }
    char at[24] = "", to[32] = "";
    if (f->pc)
        snprintf(at, sizeof(at), " at 0x%08lx", (unsigned long)f->pc);
    // The MPU lets a script's C code read everything: what it refuses is a write (or running data as
    // code, which gives no address). A program may not read either.
    if (f->cfsr & (CFSR_MMARVALID | CFSR_BFARVALID))
        snprintf(to, sizeof(to), " (%s 0x%08lx)", f->cfsr & CFSR_MMARVALID && !f->program ? "write to" : "address",
                 (unsigned long)f->addr);
    snprintf(out, cap, "%s%s%s", fault_what(f->cfsr), at, to);
}
