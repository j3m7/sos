// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault: a call with its stack in the program's own code, where the frame would go

int main(void) {
    void *volatile code = &&here;
    unsigned at = ((unsigned)code & ~7u) + 64;
here:
    __asm__ volatile("mov sp, %0\n svc 0\n" : : "r"(at));
    for (;;) {
    }
}
