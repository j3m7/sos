// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tls roots add <host>[:port] [<root-url>]` (console only; docs/design/tls-roots-add.md): find
// the root a server chains to, prove that it makes the server verify, show it, and on 'yes' add
// it to /certs/roots.pem and approve the new file. Built with SOS_FEATURE_HTTP (it fetches
// issuer certificates); certstore.c refuses `add` without it.

#ifndef SOS_CERTADD_H
#define SOS_CERTADD_H

#include "shell/shell.h"

// `args`: what follows "add" ("<host>[:port] [<root-url>]"). Checks the console and the clock.
void certadd_command(shell_t *sh, char *args);

#endif
