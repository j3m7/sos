// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/maystart.h"

#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/rootalone.h"
#include "files/stage.h"
#include "shell/shell.h"

static bool installed(const fs_file_t *f, const char *path) {
    static const char dir[] = CARD_BIN "/";
    const char *name = path + sizeof dir - 1;
    if (strncmp(path, dir, sizeof dir - 1) || !name[0] || strchr(name, '/') || fs_card_owners() != FS_OWNERS_OURS)
        return false;
    fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof *st);   // 296 bytes, at the start's deepest: not on the stack
    bool yes = st && files_root_alone(f, path, st);
    heap_release(HEAP_FILES, st);
    return yes;
}

bool native_may_start(const fs_cred_t *who, bool by_name, const fs_file_t *f, const char *path, fs_err_t *why) {
    const stage_gate_t *g = stage_gate_find("native");
    *why = FS_NOENT;
    if (g && stage_gate_allows(who, g, why))
        return true;
    return by_name && f && who->uid != SHELL_UID_NOBODY && installed(f, path);
}
