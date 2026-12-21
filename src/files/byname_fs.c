// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name, the card's side (docs/design/run-by-name.md): shell_byname()
// (shell/shell.h) over the file layer. The search and the first line are shell/byname.c's; here
// are the questions it asks of the card, each as the shell's user (files_cred()), so a directory
// or file the user may not reach is passed over or refused with the layer's own reason.

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/byname.h"
#include "shell/shell.h"

typedef struct {
    shell_t *sh;
    const fs_cred_t *who;
} lookup_t;

// The fs_stat_t (288 bytes) is this frame's alone.
static __attribute__((noinline)) bool is_file(void *ctx, const char *path) {
    const lookup_t *l = ctx;
    fs_stat_t st;
    if (fs_stat(l->who, path, &st) != FS_OK)
        return false;
    return st.kind == FS_KIND_FILE && st.name[0];
}

static int head(void *ctx, const char *path, char *buf, size_t cap, const char **why) {
    const lookup_t *l = ctx;
    // Small (80 B): stays in SRAM, as script_fs.c's
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f) {
        *why = "out of memory";
        return -1;
    }
    fs_err_t err = fs_open(f, l->who, path, FS_O_READ);
    size_t got = 0;
    if (err == FS_OK) {
        while (err == FS_OK && got < cap) {
            size_t n = 0;
            err = fs_read(f, buf + got, cap - got, &n);
            if (err != FS_OK || !n)
                break;
            got += n;
        }
        fs_close(f);
    }
    heap_release(HEAP_FILES, f);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        return -1;
    }
    return (int)got;
}

static bool resolve(void *ctx, const char *word, char *path, size_t size) {
    const lookup_t *l = ctx;
    return path_resolve(l->sh->cwd, word, path, size);
}

// Is /home/<name> a directory of the shell's user, as `cd` with no argument asks (files_home_dir())?
// A home left to someone else (a user removed and added again has a new uid, permissions.md §5)
// is root's to settle, and its `bin` is not searched. The fs_stat_t (288 bytes) is this frame's alone.
static __attribute__((noinline)) bool home_is_theirs(const fs_cred_t *who, uint16_t uid,
                                                     const char *name) {
    char home[BYNAME_PATH_MAX];
    int n = snprintf(home, sizeof(home), BYNAME_HOME_DIR "/%s", name);
    if (n < 0 || (size_t)n >= sizeof(home))
        return false;
    fs_stat_t st;
    return fs_stat(who, home, &st) == FS_OK && st.kind == FS_KIND_DIR && st.uid == uid;
}

byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords, char *path, size_t psize,
                           char *msg, size_t msize) {
    if (!sh || !word || (!strchr(word, '/') && !byname_name_ok(word)))
        return BYNAME_NOT;                      // not a name: the card isn't looked at
    // Nothing to look in: no card mounted now, or one that isn't adopted (permissions.md §6),
    // where root's credential would still get through. Never mounts one: a mistyped word must
    // not start the driver or the mount (its repair and sweep); `sd mount` and the card's own
    // detection do that.
    if (!sdcard_mounted() || fs_card_not_adopted())
        return BYNAME_NOT;
    lookup_t l = {sh, files_cred(sh)};
    static const byname_card_t card = {is_file, head, resolve};
    // The user whose `bin` comes first: root's shell and one with no user have none, nor does a
    // user whose home isn't theirs.
    const char *user = NULL;
    if (!shell_user_is_root(sh->uid) && sh->uid != SHELL_UID_NOBODY && sh->user[0] &&
        home_is_theirs(l.who, sh->uid, sh->user))
        user = sh->user;
    return byname_find(word, user, nwords, &card, &l, path, psize, msg, msize);
}
