// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// put <from> <to>: what `pkg` does last with each program, pkg_put_program() (apps/tar/card.c), as a program of its own for
// tests/tar_program.c, so that its calls are served by the firmware's files/openfiles.c. test_tar.c runs it.

#include <stdlib.h>

#include "pkg/host.h"
#include "host.h"

void say_all(shell_t *sh, ...) { (void)sh; }

__attribute__((visibility("default"))) int program_main(int argc, char **argv);
int program_main(int argc, char **argv) {
    const fs_cred_t who = { .uid = (uint16_t)atoi(argv[3]), .gid = (uint16_t)atoi(argv[3]) };
    card_begin();
    return argc == 4 ? (int)pkg_put_program(&who, argv[1], argv[2]) : -1;
}
