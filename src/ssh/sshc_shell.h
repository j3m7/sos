// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ssh <host>`: a shell on another machine, in this terminal (docs/design/ssh-client.md §8).

#ifndef SOS_SSHC_SHELL_H
#define SOS_SSHC_SHELL_H

#include "ssh/sshc_run.h"

// `to` and the port are set. Says what is wrong if it can't start.
void sshc_shell(shell_t *sh, const sshc_target_t *to);

#endif
