// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which directories mustn't go or move because someone works in them (rm.h): rm's refusals
// and mv's, apart from rm.c so every program with the file commands links the one check.

#include "files/rm.h"

#include <string.h>

#include "files/files.h"
#include "files/samepath.h"
#if SOS_HAVE_NATIVE
#include "make/make.h"
#endif
#include "shell/script.h"

// shell_core.c's: the lines of several parts that run as one job.
__attribute__((weak)) const char *list_cwd_nth(unsigned i, const shell_t **sh) {
    (void)i;
    (void)sh;
    return NULL;
}

// Is `path` `top` itself or below it, as the card names them (samepath.h)? A path too long to
// compare counts as inside.
bool rm_cwd_within(const fs_cred_t *who, const char *top, const char *path) {
    samepath_t r = samepath_move(who, top, path);
    return r != SAMEPATH_APART;
}

// Does the directory that `of`'s shell, script or job works in count? With `roots_only` another user's doesn't; nobody's does.
static bool counts(const shell_t *of, bool roots_only) { return !roots_only || !of || shell_user_is_root(shell_login_uid(of)); }

static const char *used(const fs_cred_t *cred, const shell_t *sh, bool roots_only, const char *path, const char **who) {
    *who = NULL;
    for (unsigned i = 0;; i++) {            // a directory another session is in
        const shell_t *other = shell_nth(i);
        if (!other)
            break;
        if (other != sh && counts(other, roots_only) && rm_cwd_within(cred, path, other->cwd)) {
            *who = other->io ? other->io->name : "?";
            return "another shell's working directory is in it";
        }
    }
    for (unsigned i = 0;; i++) {            // a directory a script works in (#784)
        const shell_t *owner;
        const char *cwd = script_cwd_nth(i, &owner);
        if (!cwd)
            break;
        if (counts(owner, roots_only) && rm_cwd_within(cred, path, cwd)) {
            *who = owner && owner->io ? owner->io->name : "?";
            return "a running script's working directory is in it";
        }
    }
    for (unsigned i = 0;; i++) {            // `cd d && b &`: the job's, or its shell's own while it steps
        const shell_t *owner;
        const char *cwd = list_cwd_nth(i, &owner);
        if (!cwd)
            break;
        if (counts(owner, roots_only) && rm_cwd_within(cred, path, cwd)) {
            *who = owner && owner->io ? owner->io->name : "?";
            return "a background line's working directory is in it";
        }
    }
#if SOS_HAVE_NATIVE
    for (unsigned i = 0;; i++) {            // a directory a make works in
        const shell_t *owner;
        const char *cwd = make_cwd_nth(i, &owner);
        if (!cwd)
            break;
        if (counts(owner, roots_only) && rm_cwd_within(cred, path, cwd)) {
            *who = owner && owner->io ? owner->io->name : "?";
            return "a running make's working directory is in it";
        }
    }
#endif
    return NULL;
}

const char *rm_cwd_used(const fs_cred_t *cred, const shell_t *sh, const char *path, const char **who) {
    return used(cred, sh, false, path, who);
}

const char *rm_cwd_used_by_others(const fs_cred_t *cred, const char *path, const char **who) {
    return used(cred, NULL, shell_user_is_root(cred->uid), path, who);
}

const char *rm_cwd_refusal(shell_t *sh, const char *path, const char **who) {
    *who = NULL;
    if (!strcmp(path, "/") || rm_cwd_within(files_cred(sh), path, sh->cwd))
        return "is the current directory or above it";
    return rm_cwd_used(files_cred(sh), sh, path, who);
}
