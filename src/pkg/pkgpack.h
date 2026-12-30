// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pkg pack`: a package made on the board from an app's directory, as apps/pack.py makes one on a computer; and
// `pkg build`: the same, with its program in C built first, by the directory's Makefile.

#ifndef SOS_PKGPACK_H
#define SOS_PKGPACK_H

#include <stdbool.h>

#include "shell/shell.h"

// pack|build [-f] [<directory>]: argv[0] is one of the two. False if the line isn't one of its forms (nothing is said).
bool pkgpack_command(shell_t *sh, int argc, char **argv);

// The directories running builds work in, as make_cwd_nth() (make/make.h).
const char *pkgpack_cwd_nth(unsigned i, const shell_t **sh);

#endif
