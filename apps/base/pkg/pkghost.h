// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Between pkg's host.c and tar's (apps/tar/host.c), which pkg uses for its output, its memory and its job.

#ifndef SOS_PKG_PKGHOST_H
#define SOS_PKG_PKGHOST_H

#include "shell/shell.h"

void pkg_begin(shell_t *sh);            // who runs it
void host_flush(void);                  // tar's: what was written goes out

#endif
