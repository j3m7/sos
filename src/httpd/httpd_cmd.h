// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `httpd` command (man/httpd.txt).

#ifndef SOS_HTTPD_CMD_H
#define SOS_HTTPD_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t httpd_commands[];
void httpd_help(shell_t *sh);

#endif
