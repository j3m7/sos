// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `scp` and `sftp`, files to and from other machines (man/scp.txt, man/sftp.txt), over sftpc.c.

#ifndef SOS_SFTPC_CMD_H
#define SOS_SFTPC_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t sftpc_commands[];
void sftpc_help(shell_t *sh);

#endif
