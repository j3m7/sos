// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "held", status 0. It has a file read over the registers that its own call returns with, to
// come back somewhere else and in another state: SOS puts back what was there.

#include "sos.h"

static int over(int file, unsigned *forged) {
    register int r0 __asm__("r0") = file;
    register unsigned r1 __asm__("r1");
    register int r2 __asm__("r2") = 32;
    register int r12 __asm__("r12") = SOS_CALL_READ;
    // The processor puts eight words below sp, which is a multiple of 8 here.
    __asm__ volatile("mov r1, sp\n sub r1, r1, #32\n svc #0" : "+r"(r0), "=r"(r1) : "r"(r2), "r"(r12) : "memory");
    (void)forged;
    return r0;
}

int main(void) {
    static unsigned forged[4][8] = {
        {0, 0, 0, 0, 0, 0, 0x20000000, 0x01000000},     // elsewhere
        {0, 0, 0, 0, 0, 0, 0x20000000, 0x0100000b},     // as if in an interrupt
        {0, 0, 0, 0, 0, 0, 0x20000000, 0x00000000},     // not Thumb
        {0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff},
    };
    int f = open("forged.tmp", SOS_O_RDWR | SOS_O_CREAT | SOS_O_TRUNC, 0600), bad = 0;
    if (f < 0 || write(f, forged, sizeof forged) != sizeof forged)
        return 2;
    for (int i = 0; i < 4; i++) {
        long long at = i * 32;
        bad |= seek(f, &at, SOS_SEEK_SET) != 0 || over(f, forged[i]) != 32;
    }
    bad |= close(f) || unlink("forged.tmp");
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
