// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_GLOB_FS_H
#define SOS_GLOB_FS_H

// The SD card's directory reader for the shell's pattern expansion (shell/globexp.h,
// docs/design/globbing.md §4.3): the file layer's fs_readdir() as the shell (files_cred()), paths
// resolved against the shell's working directory. Names are matched by their bytes, as the card
// (ext4) compares them.

#include "shell/globexp.h"
#include "shell/shell.h"

// Which card a line's patterns are matched on.
typedef enum {
    GLOB_CARD_MOUNTED,          // the one that is mounted, if any
    GLOB_CARD_QUIET,            // one is mounted if it can be, with nothing said
    GLOB_CARD_NEEDED,           // one is mounted, and a failure said
} glob_card_t;

// A reader for `sh`. NULL when there is none: with GLOB_CARD_NEEDED, *why is "" when the mount said why
// to `sh` already, else the reason; without it, *why is NULL and the patterns stay as typed.
glob_fs_t *glob_fs_begin(shell_t *sh, glob_card_t card, const char **why);

// Done with it (NULL is fine).
void glob_fs_end(glob_fs_t *fs);

#endif
