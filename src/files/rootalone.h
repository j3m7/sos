// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Is this open file root's, so that nobody else can change it or put another in its place? Asked before what is in it is given to
// other people's programs too (docs/design/shared-code.md §5): code that several programs share, and libraries. Stricter
// than files_untrusted_why() (files.h): it asks about the open file too, sticky directories are a no, and so is any doubt.

#ifndef SOS_ROOTALONE_H
#define SOS_ROOTALONE_H

#include <stdbool.h>

#include "fs/fs.h"

// `path`, from the top and as path_resolve() makes it, still names the file that is open. The file, and each directory from the top
// on, is owner 0's, and neither its group nor others can write it, sticky or not. SOS follows no links, so none is on the way.
// *st is the file's. It is asked with SOS's own rights: who opened it may not be able to look into a directory.
bool files_root_alone(const fs_file_t *f, const char *path, fs_stat_t *st);

#endif
