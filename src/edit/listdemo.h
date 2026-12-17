// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_LISTDEMO_H
#define SOS_LISTDEMO_H

#include "shell/shell.h"

// `listdemo [<rows>]`, test builds only (-DSOS_TEST_COMMANDS=ON): a list of made-up rows, to
// try the list view (fslist.h, #966) on a board before a program uses it. See listdemo.c.
void listdemo_command(shell_t *sh, int argc, char **argv);

#endif
