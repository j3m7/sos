// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_GLOB_FS_H
#define SOS_GLOB_FS_H

// The SD card's directory reader for the shell's pattern expansion (shell/globexp.h,
// docs/design/globbing.md §4.3): the file layer's fs_readdir() as the shell (files_cred()), over
// FatFs its long names, paths resolved against the shell's working directory, case folded as
// the card folds (fs_name_fold(): over FatFs, its ff_wtoupper()).

#include "shell/globexp.h"
#include "shell/shell.h"

// A reader for `sh`, the card mounted. NULL when it can't be: *why is "" when the mount said why
// to `sh` already, else the reason.
glob_fs_t *glob_fs_begin(shell_t *sh, const char **why);

// Done with it (NULL is fine).
void glob_fs_end(glob_fs_t *fs);

#endif
