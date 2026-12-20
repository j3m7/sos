// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files_warn_untrusted() (files.h): what a root shell says before it runs or installs a file that
// isn't root's alone to change (docs/design/permissions.md §7). A file of its own so that the
// commands that call it need none of files.c to be tested.

#include "files/files.h"

#include "fs/fs.h"
#include "shell/shell.h"

#include <string.h>

// The fs_stat_t (288 bytes) and the directory's path (256) are this frame's alone.
__attribute__((noinline)) void files_warn_untrusted(shell_t *sh, const char *cmd, const char *path) {
    if (!sh || !shell_is_root(sh))
        return;
    fs_stat_t st;
    if (fs_stat(files_cred(sh), path, &st) != FS_OK || st.kind == FS_KIND_DIR)
        return;
    if (st.uid != 0 || (st.mode & 022u)) {
        shell_eprintf(sh, "%s: warning: %.100s isn't root's, or group or others can write it: "
                          "read it before you trust it\n", cmd, path);
        return;
    }
    // Its directory: whoever may change the directory may rename another file over this one
    // before it is read, unless the directory is sticky (as /var/inbox is).
    const char *slash = strrchr(path, '/');
    if (!slash)
        return;
    char dir[256];                      // the file commands' paths (a name: 255 bytes)
    size_t n = slash == path ? 1 : (size_t)(slash - path);
    if (n >= sizeof(dir))
        return;
    memcpy(dir, path, n);
    dir[n] = '\0';
    if (fs_stat(files_cred(sh), dir, &st) != FS_OK)
        return;
    if (st.uid != 0 || ((st.mode & 022u) && !(st.mode & 01000u)))
        shell_eprintf(sh, "%s: warning: %.100s is in a directory that isn't root's alone: "
                          "read it before you trust it\n", cmd, path);
}
