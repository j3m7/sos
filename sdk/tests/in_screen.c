// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// in_screen fault|loop|exit: opens the screen, then ends so. For ends-board.py: the terminal must be the shell's again.
// in_screen keys <name>: says "<name> got <key>, <how many>" for each until q. For two-board.py: two of these at once.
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
    if (!strcmp(argv[1], "keys")) {
        char text[80];
        int key = 0;
        for (int n = 0; key != 'q'; n++) {
            snprintf(text, sizeof text, "%s got %c, %d", argc > 2 ? argv[2] : "it", key > ' ' && key < 127 ? key : '-', n);
            screen_row(1);
            screen_text(0, text);
            screen_show();
            key = screen_key(-1);
        }
        screen_close();
        printf("%s is done\n", argc > 2 ? argv[2] : "it");
        return 0;
    }
    if (!strcmp(argv[1], "loop"))
        for (;;)
            __asm__ volatile("");
    return 0;
}
