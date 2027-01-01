// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What extracting changes on the card where it has to look first (extract.c): each function is one look and the change that
// follows from it, with nothing of anybody else's between the two. In the firmware that is so because all of it is one pass of
// core 0's main loop (extract_card.c). A program asks for it with one call each (files/openfiles_abi.h).

#ifndef SOS_EXTRACT_CARD_H
#define SOS_EXTRACT_CARD_H

#include <stdbool.h>

#include "fs/fs.h"
#include "shell/shell.h"

// Is what the name leads to the file or directory that the run made?
typedef enum { EXTRACT_OURS, EXTRACT_OTHER, EXTRACT_UNKNOWN } extract_ours_t;     // OTHER: another one, or none. UNKNOWN: the card can't say

#define EXTRACT_KEEP_MODE (~0u)

// A program (apps/tar/): a stop ends it where it is, and nothing of it runs any more.
#ifdef SOS_PROGRAM
#define EXTRACT_ENDS_AT_ONCE 1
#else
#define EXTRACT_ENDS_AT_ONCE 0
#endif

// The directory made, private or as any new one. *look: FS_OK, and *id is which one it is; or why the card didn't say, though it was made.
fs_err_t extract_dir_make(const fs_cred_t *who, const char *path, bool is_private, fs_id_t *id, fs_err_t *look);
// A date (NULL: none), then a mode, for the directory `id`. What the two sets answer isn't told: then it stays as it was.
extract_ours_t extract_dir_finish(const fs_cred_t *who, const char *path, const fs_id_t *id, const fs_time_t *date, unsigned mode);
// A directory from before the run, if it is the caller's own: only the bits that it and `mode` both have. Never wider.
void extract_dir_narrow(const fs_cred_t *who, const char *path, unsigned mode);
// An empty directory in a file's way. *in_use: why it can't go though it is empty, as somebody works in it.
fs_err_t extract_dir_remove(shell_t *sh, const char *path, const char **in_use);
// A file in a directory's way.
fs_err_t extract_file_remove(const fs_cred_t *who, const char *path);

// The temporary `part`, which is the file `id`, gets the name `dest`; FS_EXIST if that is taken and not to be replaced. `look`: it is
// asked first whether it is still that file, which a replacement always does. *ours other than EXTRACT_OURS: nothing was renamed.
fs_err_t extract_part_place(const fs_cred_t *who, const char *part, const char *dest, const fs_id_t *id, bool look, bool replace,
                            extract_ours_t *ours);
// Just after that, for one that was private until then.
void extract_far_mode(const fs_cred_t *who, const char *dest, const fs_id_t *id, unsigned mode);
// It goes. FS_NOENT: it isn't there any more, or another file is.
fs_err_t extract_part_drop(const fs_cred_t *who, const char *part, const fs_id_t *id);

#endif
