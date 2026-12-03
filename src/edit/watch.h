// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `watch [-n <seconds>] <line>` (#718): run a line every interval, full screen (watch.c).

#ifndef SOS_WATCH_H
#define SOS_WATCH_H

#include "shell/shell.h"

void watch_command(shell_t *sh, int argc, char **argv);

#endif
