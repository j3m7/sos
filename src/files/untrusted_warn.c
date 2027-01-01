// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files_warn_untrusted() (files.h): what a root shell says before it runs or installs a file that
// isn't root's alone to change (docs/design/permissions.md §7).

#include "files/files.h"

#include "fs/fs.h"
#include "shell/shell.h"

bool files_warn_untrusted(shell_t *sh, const char *cmd, const char *path) {
    if (!sh || !shell_is_root(sh))
        return false;
    fs_stat_t st;
    if (fs_stat(files_cred(sh), path, &st) != FS_OK)        // the command says it
        return false;
    const char *why = files_untrusted_why(files_cred(sh), 0, path, NULL, 0);
    if (why)
        shell_eprintf(sh, "%s: warning: %.100s %s: read it before you trust it\n", cmd, path, why);
    return why;
}
