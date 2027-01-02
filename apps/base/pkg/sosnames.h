// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PKG_SOSNAMES_H
#define SOS_PKG_SOSNAMES_H

#include <stdbool.h>

// A command that no package may bring, whether or not this firmware has it: whoever types it means SOS's own, and mustn't get somebody's
// program one day because a firmware came without it. `pkg` is the package base's alone: pkgcmd.c says so.
bool pkg_name_sos_only(const char *name);

#endif
