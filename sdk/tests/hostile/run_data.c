// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, running its own data

int code[] = {0x47702000};
int main(void) {                        // no call by a pointer: with -mfdpic that would take code[] for a descriptor
    __asm__ volatile("bx %0" : : "r"((unsigned)code | 1));
    return 0;
}
