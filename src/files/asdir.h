// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A path that ends in '/' names a directory, as on Linux. path_resolve() drops the '/', so a
// command checks the path as typed before it uses the resolved one. In a header, so that a
// command's host test needs no other source for it.

#ifndef SOS_ASDIR_H
#define SOS_ASDIR_H

#include "files/path.h"
#include "fs/fs.h"

// FS_NOTDIR if `typed` names a directory (path_names_dir()) and `path`, what it resolved to, is
// there and isn't one (a symbolic link isn't: none is followed). Otherwise FS_OK: a path that
// is missing, or can't be looked up, is for the call that follows to report. Not inlined: the
// fs_stat_t (296 bytes) is this frame's alone.
static __attribute__((noinline, unused)) fs_err_t asdir_check(const fs_cred_t *who,
                                                              const char *typed,
                                                              const char *path) {
    fs_stat_t st;
    if (!path_names_dir(typed) || fs_stat(who, path, &st) != FS_OK || st.kind == FS_KIND_DIR)
        return FS_OK;
    return FS_NOTDIR;
}

#endif
