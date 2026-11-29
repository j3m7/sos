// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_IMAPTEST_H
#define SOS_IMAPTEST_H

#include "shell/shell.h"

// `imaptest <host>[:port] [user]`, test builds only (SOS_TEST_COMMANDS): an IMAP exchange over
// implicit TLS, for email phase 0 (imaptest.c, docs/design/email.md §7).
void imaptest_command(shell_t *sh, int argc, char **argv);

#endif
