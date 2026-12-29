// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// in_screen fault|loop|exit: opens the screen, then ends so. For ends-board.py: the terminal must be the shell's again.
#include <screen.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    int rows, cols;
    if (argc < 2 || screen_open(&rows, &cols) < 0)
        return 2;
    printf("in the screen\n");
    fflush(stdout);
    if (!strcmp(argv[1], "fault"))
        return *(volatile int *)0x20000000;
    if (!strcmp(argv[1], "loop"))
        for (;;)
            __asm__ volatile("");
    return 0;
}
