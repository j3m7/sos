// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What pkg asks of SOS that the file layer and the shell it was written for don't say: host.c has it by a program's calls,
// tests/test_pkg_cmd.c its own.

#ifndef SOS_PKG_HOST_H
#define SOS_PKG_HOST_H

#include <stddef.h>

#include "fs/fs.h"

// Random bytes for a key that is to last, after SOS has looked at its checks of them. NULL, or why there are none.
const char *pkg_key_random(void *to, size_t len);

// The new program `from` over the one at `to`, or to a name that is free. Over one of root's: with its group, if that isn't root's
// own, and without what was taken from its 0755. So one that root closed, to all or to a group, stays so.
fs_err_t pkg_put_program(const fs_cred_t *who, const char *from, const char *to);

#endif
