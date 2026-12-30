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

// A directory (absolute, ending in '/') that can't be read: its open fails (after -1), or its
// read after `after` entries ("disk error"). NULL: none. stub_glob_fs_set() clears it.
void stub_glob_fs_bad(const char *dir, int after);

// Directories opened since the last stub_glob_fs_set().
int stub_glob_fs_opens(void);

// The card the last line's patterns asked for (glob_card_t), and forget it; -1: no line had any.
int stub_glob_fs_asked(void);

#endif
