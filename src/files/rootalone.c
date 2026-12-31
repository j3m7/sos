// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/rootalone.h"

#include <string.h>

static bool roots(const fs_stat_t *st, fs_kind_t kind) {
    return st->kind == kind && st->uid == 0 && !(st->mode & 022u);
}

static bool plain(const char *path) {
    return path[0] == '/' && !strstr(path, "//") && !strstr(path, "/../") && !strstr(path, "/./");
}

bool files_root_alone(const fs_file_t *f, const char *path, fs_stat_t *st) {
    fs_stat_t at;
    char dir[256];
    size_t n = strlen(path);
    if (!plain(path) || n >= sizeof dir || fs_fstat(f, st) != FS_OK || !roots(st, FS_KIND_FILE))
        return false;
    if (fs_stat(&FS_SYSTEM, path, &at) != FS_OK || at.kind != FS_KIND_FILE || at.id.ino != st->id.ino || at.id.gen != st->id.gen)
        return false;
    memcpy(dir, path, n + 1);
    do {
        char *slash = strrchr(dir, '/');
        slash[slash == dir] = '\0';     // the top keeps its own
        if (fs_stat(&FS_SYSTEM, dir, &at) != FS_OK || !roots(&at, FS_KIND_DIR))
            return false;
    } while (dir[1]);
    return true;
}
