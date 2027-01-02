// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What path_resolve() loses of a typed path, checked as Linux would. It takes ".." off as text,
// where Linux walks the path: "nosuch/../x" and "file/../x" are errors there. And it drops a
// final '/', which names a directory. A command asks here about the path as typed before it
// uses the resolved one. In a header, so that a command's host test needs no other source for
// it.

#ifndef SOS_ASDIR_H
#define SOS_ASDIR_H

#include <string.h>

#include "files/path.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"

#ifdef SOS_PROGRAM
fs_err_t files_may_pass(const char *dir);       // apps/tar/card.c
#endif

// FS_OK if the first `len` bytes of `typed`, from `cwd`, are a directory `who` may pass through,
// else why not. Not inlined: the path and the fs_stat_t (296 bytes) are this frame's alone.
static __attribute__((noinline, unused)) fs_err_t asdir_passes(const fs_cred_t *who,
                                                               const char *cwd,
                                                               const char *typed, size_t len) {
    char dir[256];
    fs_stat_t st;
    if (!path_resolve_n(cwd, typed, len, dir, sizeof(dir)))
        return FS_NAMETOOLONG;
    if (!strcmp(dir, "/"))
        return FS_OK;
    fs_err_t err = fs_stat(who, dir, &st);
    if (err != FS_OK)
        return err;
    if (st.kind != FS_KIND_DIR)
        return FS_NOTDIR;
#ifdef SOS_PROGRAM                      // it doesn't know its groups: SOS says
    return files_may_pass(dir);
#else
    return fs_access_ok(who, st.uid, st.gid, st.mode, true, FS_ACC_X) ? FS_OK : FS_ACCES;
#endif
}

// Whether every ".." in `typed` can be followed: what stands left of it must be a directory `who`
// may pass through. Only a ".." after a name is looked up (".." and "../.." from the working
// directory read nothing, nor does a path without ".."). `cwd` itself is not looked at.
static __attribute__((unused)) fs_err_t asdir_dots(const fs_cred_t *who, const char *cwd,
                                                   const char *typed) {
    bool named = false;                 // the last component but "." is a name
    for (const char *p = typed; *p;) {
        while (*p == '/')
            p++;
        const char *c = p;
        while (*p && *p != '/')
            p++;
        size_t n = (size_t)(p - c);
        if (!n || (n == 1 && c[0] == '.'))
            continue;
        bool up = n == 2 && c[0] == '.' && c[1] == '.';
        if (up && named) {
            fs_err_t err = asdir_passes(who, cwd, typed, (size_t)(c - typed));
            if (err != FS_OK)
                return err;
        }
        named = !up;
    }
    return FS_OK;
}

// asdir_names_dir()'s fs_stat_t (296 bytes) is its frame's alone, not under asdir_dots().
static __attribute__((noinline, unused)) fs_err_t asdir_names_dir(const fs_cred_t *who,
                                                                  const char *path) {
    fs_stat_t st;
    if (fs_stat(who, path, &st) != FS_OK || st.kind == FS_KIND_DIR)
        return FS_OK;
    return FS_NOTDIR;
}

// asdir_dots(), then FS_NOTDIR if `typed` names a directory (path_names_dir()) and `path`, what it
// resolved to, is there and isn't one (a symbolic link isn't: none is followed). A path that is
// missing, or can't be looked up, is for the call that follows to report.
static __attribute__((unused)) fs_err_t asdir_check(const fs_cred_t *who, const char *cwd,
                                                    const char *typed, const char *path) {
    fs_err_t err = asdir_dots(who, cwd, typed);
    if (err != FS_OK || !path_names_dir(typed))
        return err;
    return asdir_names_dir(who, path);
}

#endif
