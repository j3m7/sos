// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `progmem` says of the copies of programs' code in flash (native/codecopy.h), `progmem -v`, how much each program was used,
// `progmem empty`, root's, which erases them (each of these starts a job), and `progmem flash on|off`, root's setting. Built with SOS_CODE_IN_FLASH only.

#ifndef SOS_CODECOPY_CMD_H
#define SOS_CODECOPY_CMD_H

#include "shell/shell.h"

void codecopy_cmd_list(shell_t *sh);    // nothing at all if there is none
void codecopy_cmd_use(shell_t *sh);
void codecopy_cmd_empty(shell_t *sh);
void codecopy_cmd_switch(shell_t *sh, bool on);

#endif
