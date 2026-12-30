// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file of `wg import`, from the card. It has a private key: internal RAM, wiped.

#include "net/wg_file.h"

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"

static void say(shell_t *sh, const char *arg, const char *why) {
    shell_eprintf(sh, "wg import: %s: %s\n", arg, why);
    shell_job_failed(sh);
}

char *wg_file_read(shell_t *sh, const char *arg, size_t *len) {
    char path[SHELL_PATH_MAX];
    fs_file_t f;
    *len = 0;
    if (!sdcard_mount(sh))
        return NULL;
    if (!path_resolve(sh->cwd, arg, path, sizeof(path))) {
        say(sh, arg, "path too long");
        return NULL;
    }
    fs_err_t err = asdir_check(files_cred(sh), sh->cwd, arg, path);
    if (err == FS_OK)
        err = fs_open(&f, files_cred(sh), path, FS_O_READ);
    if (err != FS_OK) {
        say(sh, arg, fs_strerror(err));
        return NULL;
    }
    char *text = NULL;
    const char *why = NULL;
    if (fs_size(&f) >= WG_FILE_MAX)
        why = "too big for a WireGuard file";
    else if (!(text = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, WG_FILE_MAX)))
        why = fs_strerror(FS_NOMEM);
    else if ((err = fs_read(&f, text, WG_FILE_MAX - 1, len)) != FS_OK)
        why = fs_strerror(err);
    (void)fs_close(&f);
    if (why) {
        say(sh, arg, why);
        wg_file_free(text, WG_FILE_MAX);
        return NULL;
    }
    return text;
}

void wg_file_free(char *text, size_t len) {
    if (text)
        keyprov_wipe(text, len);
    heap_release(HEAP_FILES, text);
}
