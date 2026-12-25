// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The commands of the SSH client: `ssh <host>` and `ssh-keygen` (man/ssh.txt, man/ssh-keygen.txt).
// `ssh` alone is the server's status (ssh_cmd.h).

#ifndef SOS_SSHC_CMD_H
#define SOS_SSHC_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t sshc_commands[];
void sshc_help(shell_t *sh);

#endif
