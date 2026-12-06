// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake card stub_glob_fs.c's reader reads (see there).

#ifndef STUB_GLOB_FS_H
#define STUB_GLOB_FS_H

#include <stdbool.h>

// The card: absolute paths, NULL-terminated, a trailing '/' marking a directory (list each
// directory too); NULL for none. Kept, not copied.
void stub_glob_fs_set(const char *const *paths);

// Make the mount fail (it says "no card") or work again.
void stub_glob_fs_fail(bool fail);

// Directories opened since the last stub_glob_fs_set().
int stub_glob_fs_opens(void);

#endif
