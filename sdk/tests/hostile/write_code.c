// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing its own code

int main(void) {
    void *volatile code = &&here;       // not `main`: with -mfdpic that is a descriptor's address, in the data
    *(volatile int *)((unsigned)code & ~3u) = 0;
here:
    return 0;
}
