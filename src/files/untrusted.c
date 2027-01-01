// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files_untrusted_why() (files.h): can someone other than its owner and root change what is at a path
// (docs/design/permissions.md §7)? A file of its own, without the shell, so that whoever asks needs none of files.c to
// be tested.

#include "files/files.h"

#include "fs/fs.h"

#include <stdio.h>
#include <string.h>

#define WHY_FILE "isn't root's, or group or others can write it"
#define WHY_DIR "is in a directory that isn't root's alone"
#define WHY_ABOVE "is below a directory that isn't root's alone"
#define WHY_BLIND "is below a directory that can't be looked at"
#define WHY_UNSEEN "can't be looked at"
#define WHY_DEEP "is in a directory whose path is too long to check"

// The fs_stat_t (296 bytes) and the directory's path (256) are this frame's alone.
__attribute__((noinline)) const char *files_untrusted_why(const fs_cred_t *who, uint16_t owner,
                                                           const char *path, char *at, size_t at_size) {
    fs_stat_t st;
    if (at)
        *at = '\0';
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK && err != FS_NOENT && err != FS_NOPATH)
        return WHY_UNSEEN;
    // None there yet: whoever may put one there before it is opened has the say. In a sticky directory that is anyone.
    bool there = err == FS_OK && st.kind != FS_KIND_DIR;
    if (there && ((st.uid != 0 && st.uid != owner) || (st.mode & 022u))) {
        if (at)
            snprintf(at, at_size, "%s", path);
        return WHY_FILE;
    }
    // Its directory: whoever may change the directory may rename another file over this one
    // before it is read, unless the directory is sticky (as /var/inbox is). So with each directory on the
    // way to it, and the directory in it.
    const char *slash = strrchr(path, '/');
    if (!slash)
        return NULL;
    char dir[256];                      // the file commands' paths (a name: 255 bytes)
    size_t n = slash == path ? 1 : (size_t)(slash - path);
    if (n >= sizeof(dir))               // not looked at, so not vouched for (#1427): an archive
        return WHY_DEEP;                // or SFTP makes such places, no command names a file there
    memcpy(dir, path, n);
    dir[n] = '\0';
    for (const char *why = WHY_DIR;; why = WHY_ABOVE) {
        err = fs_stat(who, dir, &st);
        if (err != FS_OK && (there || (err != FS_NOENT && err != FS_NOPATH)))
            return WHY_BLIND;
        if (err == FS_OK && ((st.uid != 0 && st.uid != owner) ||
                             ((st.mode & 022u) && !(there && (st.mode & 01000u))))) {
            if (at)
                snprintf(at, at_size, "%s", dir);
            return why;
        }
        there = there || err == FS_OK;      // the next one has this directory in it
        char *up = strrchr(dir, '/');
        if (!up || !up[1])                  // the top was the last
            return NULL;
        up[up == dir] = '\0';
    }
}
