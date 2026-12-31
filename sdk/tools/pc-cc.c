// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's `cc` on a PC: its front end (apps/cc/cc.c), and behind it our compiler built for the PC, TCC. For the board's
// Makefiles (build-self.sh).

#include <stdio.h>
#include <unistd.h>

int compiler_main(int argc, char **argv) {
    (void)argc;
    execv(TCC, argv);
    perror(TCC);
    return 1;
}
