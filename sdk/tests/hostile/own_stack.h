// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A call to SOS from a stack of the program's own, which ends at `top`.
#include "sos.h"

static __attribute__((noinline)) int on_it(unsigned top) {
    register int r0 __asm__("r0") = 1;
    register const char *r1 __asm__("r1") = "on it\n";
    register int r2 __asm__("r2") = 6;
    register int r12 __asm__("r12") = SOS_CALL_WRITE;
    __asm__ volatile("mov r4, sp\n mov sp, %4\n svc 0\n mov sp, r4\n"
                     : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12), "r"(top & ~7u) : "r3", "r4", "lr", "cc", "memory");
    return r0;
}
