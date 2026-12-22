// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See mail_owner.h. docs/design/permissions.md §9.

#include "mail/mail_owner.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/mail_cmd.h"
#include "mail/mailkey.h"
#include "mail/mailpath.h"
#include "mail/store.h"
#include "mail/sync.h"

#define TREES 5                         // the Maildir, _state, _drafts, _out and _saved
#define DEPTH_MAX 8                     // Maildir/<folder>/cur/<file>, _state/<name>/answered/...
#define PER_STEP 16                     // entries given in one pass of the main loop
#define SHOW_EVERY 500                  // a count line each this many files

static const mail_path_t trees[TREES] = {MAIL_P_MAILDIR, MAIL_P_STATE, MAIL_P_DRAFTS, MAIL_P_OUT,
                                         MAIL_P_SAVED};

typedef struct {
    shell_t *sh;
    const fs_cred_t *who;               // root's: every change is root's
    mail_ref_t from, to;
    char spec[MAIL_SPEC_MAX];
    unsigned tree;                      // the tree being given (0..TREES)
    char path[MAIL_SYNC_PATH_MAX];      // the directory being read, down to its depth
    uint16_t len[DEPTH_MAX];            // path length of each depth's directory
    uint64_t pos[DEPTH_MAX];
    unsigned depth;
    bool fresh;                         // the tree's top is given before its entries
    unsigned files, dirs, moved;
    unsigned shown;
    fs_dir_t d;
    fs_stat_t ent;
} owner_job_t;

static bool give_inode(owner_job_t *j, const char *path, unsigned *count) {
    fs_stat_t one;
    fs_err_t err = fs_stat(j->who, path, &one);
    if (err == FS_OK && one.uid == j->to.uid && one.gid == j->to.uid)
        return true;                    // given already (a run that went on)
    if (err == FS_OK)
        err = fs_set_owner(j->who, path, j->to.uid, j->to.uid);
    if (err != FS_OK) {
        shell_eprintf(j->sh, "mail owner: %s: %s\n", path, fs_strerror(err));
        return false;
    }
    (*count)++;
    return true;
}

static void finish(shell_t *sh, owner_job_t *j, const char *how, bool ok) {
    if (how)
        shell_eprintf(sh, "mail owner: %s\n", how);
    if (!ok)
        shell_job_failed(sh);
    mail_lock_release();
    heap_release(HEAP_MAIL, j);
}

// The five directories moved into the new owner's /var/mail/<uid>: made if there is none, the
// owner's at 0700. A tree that isn't there (an account that never sent a message) is skipped; one
// that is there already under the new owner (a run that went on) too.
// The new owner's /var/mail/<uid>: not there (made private and theirs), or a directory, not a
// link, that is theirs (put right to 0700). Anything else is refused: a link or a file, or
// another user's directory, would take their mail somewhere else.
static const char *own_top(owner_job_t *j, bool make) {
    char top[32];
    if (!mail_dir_data(j->to.uid, top, sizeof(top)))
        return "the path doesn't fit";
    fs_stat_t *st = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*st));
    if (!st)
        return mail_store_oom;
    const char *why = NULL;
    fs_err_t err = fs_stat(j->who, top, st);
    if (err == FS_NOENT || err == FS_NOPATH) {
        if (make) {
            err = fs_mkdir_flags(j->who, top, FS_O_PRIVATE);
            if (err == FS_OK)
                err = stage_put_right(j->who, top, FS_MODE_DIR_PRIVATE, j->to.uid, NULL);
        } else {
            err = FS_OK;
        }
    } else if (err == FS_OK) {
        if (st->kind != FS_KIND_DIR || st->uid != j->to.uid)
            why = "that user's mail directory isn't a directory of theirs (root looks at "
                  "/var/mail first)";
        else if (make)
            err = stage_put_right(j->who, top, FS_MODE_DIR_PRIVATE, j->to.uid, NULL);
    }
    heap_release(HEAP_MAIL, st);
    return why ? why : err == FS_OK ? NULL : fs_strerror(err);
}

static const char *move_trees(owner_job_t *j) {
    char src[MAIL_SYNC_PATH_MAX], dst[MAIL_SYNC_PATH_MAX];
    fs_stat_t st;
    const char *top_why = own_top(j, true);
    if (top_why)
        return top_why;
    fs_err_t err;
    for (unsigned t = 0; t < TREES; t++) {
        if (!mail_path(trees[t], &j->from, NULL, src, sizeof(src)) ||
            !mail_path(trees[t], &j->to, NULL, dst, sizeof(dst)))
            return "the path doesn't fit";
        if (fs_stat(j->who, src, &st) != FS_OK)
            continue;                   // nothing there, or moved by the run this one goes on from
        if (t > 0) {                    // the directory above the new place (_state/ and the others)
            char *slash = strrchr(dst, '/');
            *slash = '\0';
            err = fs_mkdir_flags(j->who, dst, FS_O_PRIVATE);
            if (err == FS_OK)
                err = fs_set_owner(j->who, dst, j->to.uid, j->to.uid);
            if (err != FS_OK && err != FS_EXIST)
                return fs_strerror(err);
            if (!mail_path(trees[t], &j->to, NULL, dst, sizeof(dst)))
                return "the path doesn't fit";
        }
        err = fs_rename(j->who, src, dst, 0);
        if (err != FS_OK)
            return fs_strerror(err);
        j->moved++;
    }
    return NULL;
}

static bool owner_step(shell_t *sh, void *arg, bool cancel) {
    owner_job_t *j = arg;
    if (cancel) {
        finish(sh, j, "stopped: run it again to go on", false);
        return false;
    }
    if (!shell_job_room(sh, 160))
        return true;
    for (unsigned n = 0; n < PER_STEP; n++) {
        if (j->tree >= TREES)
            break;
        if (j->depth == 0 && j->fresh) {
            // The top of a tree: its own inode first.
            if (!mail_path(trees[j->tree], &j->from, NULL, j->path, sizeof(j->path))) {
                finish(sh, j, "the path doesn't fit", false);
                return false;
            }
            fs_stat_t st;
            if (fs_stat(j->who, j->path, &st) != FS_OK || st.kind != FS_KIND_DIR) {
                j->tree++;              // not there: nothing to give
                continue;
            }
            if (!give_inode(j, j->path, &j->dirs)) {
                finish(sh, j, NULL, false);
                return false;
            }
            j->len[0] = (uint16_t)strlen(j->path);
            j->pos[0] = 0;
            j->fresh = false;
            continue;
        }
        if (j->depth == 0 && !j->fresh && j->pos[0] == UINT64_MAX) {
            j->tree++;
            j->fresh = true;
            continue;
        }
        // One entry of the directory at this depth.
        j->path[j->len[j->depth]] = '\0';
        fs_err_t err = fs_opendir(&j->d, j->who, j->path);
        j->ent.name[0] = '\0';
        if (err == FS_OK) {
            if (j->pos[j->depth])
                err = fs_dir_seek(&j->d, j->pos[j->depth]);
            if (err == FS_OK)
                err = fs_readdir(&j->d, &j->ent);
            j->pos[j->depth] = fs_dir_tell(&j->d);
            fs_closedir(&j->d);
        }
        if (err != FS_OK) {
            shell_eprintf(sh, "mail owner: %s: %s\n", j->path, fs_strerror(err));
            finish(sh, j, NULL, false);
            return false;
        }
        if (!j->ent.name[0]) {          // the end of this directory: up one, or the tree is done
            if (j->depth == 0)
                j->pos[0] = UINT64_MAX;
            else
                j->depth--;
            continue;
        }
        size_t at = j->len[j->depth];
        int w = snprintf(j->path + at, sizeof(j->path) - at, "/%s", j->ent.name);
        if (w < 0 || at + (size_t)w >= sizeof(j->path) || strchr(j->ent.name, '/')) {
            finish(sh, j, "a name is too long to give", false);
            return false;
        }
        bool dir = j->ent.kind == FS_KIND_DIR;
        if (!give_inode(j, j->path, dir ? &j->dirs : &j->files)) {
            finish(sh, j, NULL, false);
            return false;
        }
        if (dir && j->depth + 1 < DEPTH_MAX) {
            j->depth++;
            j->len[j->depth] = (uint16_t)(at + (size_t)w);
            j->pos[j->depth] = 0;
        } else if (dir) {
            finish(sh, j, "a directory is nested too deep to give", false);
            return false;
        }
    }
    if (j->files >= j->shown + SHOW_EVERY) {
        j->shown = j->files;
        shell_printf(sh, "mail owner: %u files given so far...\n", j->files);
    }
    if (j->tree < TREES) {
        shell_job_ready(sh);
        return true;
    }
    const char *err = move_trees(j);
    if (err) {
        shell_eprintf(sh, "mail owner: the directories can't be moved: %s\n", err);
        finish(sh, j, NULL, false);
        return false;
    }
    // The old file and the mark last: a run cut before this goes on from the mark.
    err = mail_store_remove(&j->from);
    if (err && strcmp(err, "no such account") != 0) {
        shell_eprintf(sh, "mail owner: the old account file can't be removed: %s\n", err);
        finish(sh, j, NULL, false);
        return false;
    }
    err = mail_store_unmark(j->who, &j->to);
    if (err) {
        shell_eprintf(sh, "mail owner: the mark can't be removed: %s\n", err);
        finish(sh, j, NULL, false);
        return false;
    }
    char from[MAIL_SPEC_MAX], to[MAIL_SPEC_MAX];
    mail_ref_label(&j->from, 0xffff, from, sizeof(from));
    mail_ref_label(&j->to, 0xffff, to, sizeof(to));
    shell_printf(sh, "mail: account '%s' is now '%s': %u file(s) and %u director(ies) given, %u "
                     "tree(s) moved\n", from, to, j->files, j->dirs, j->moved);
    shell_log_change(sh, "mail: account %s given to %s (%u files)", from, to, j->files);
    finish(sh, j, NULL, true);
    return false;
}

// What must be true before anything is written, and the new owner's account file (opened with the
// old owner's seal, sealed with the new, never asked for) and its mark. NULL, or why not.
static const char *prepare(shell_t *sh, owner_job_t *j) {
    uint16_t was = 0;
    const char *top = own_top(j, false);
    if (top)
        return top;
    bool resuming = mail_store_marked(&j->to, &was);
    if (resuming && was != j->from.uid)
        return "another move to that user is half done (its mark names someone else): root "
               "removes the mark and its account file";
    bool there = mail_store_exists(&j->to);
    if (there && !resuming)
        return "that user has an account of that name";
    char path[MAIL_SYNC_PATH_MAX];
    fs_stat_t *h = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*h));
    if (!h)
        return mail_store_oom;
    const char *why = NULL;
    for (unsigned t = 0; t < TREES && !why; t++) {
        // Mail the new owner keeps under that name (`mail remove` leaves it): the rename would
        // find a directory there. Not so for a run that went on: its trees are moved already.
        if (!mail_path(trees[t], &j->to, NULL, path, sizeof(path)))
            why = "the path doesn't fit";
        else if (fs_stat(j->who, path, h) == FS_OK) {
            char src[MAIL_SYNC_PATH_MAX];
            if (mail_path(trees[t], &j->from, NULL, src, sizeof(src)) &&
                fs_stat(j->who, src, h) == FS_OK)
                why = "that user keeps mail under that name already (root removes it first)";
        }
    }
    heap_release(HEAP_MAIL, h);
    if (why)
        return why;
    if (there)
        return NULL;                    // a run that went on: the file and the mark are written
    mail_account_t *a = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*a));
    char *pw = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, MAIL_PASSWORD_MAX + 1);
    if (!a || !pw) {
        if (a)
            heap_release(HEAP_MAIL, a);
        if (pw)
            heap_release(HEAP_MAIL, pw);
        return mail_store_oom;
    }
    why = mail_store_load(&j->from, a);
    if (!why)
        why = mailkey_open(a, pw, MAIL_PASSWORD_MAX + 1);
    if (!why) {
        a->owner = j->to.uid;
        why = mailkey_seal(a, pw, strlen(pw));
    }
    keyprov_wipe(pw, MAIL_PASSWORD_MAX + 1);
    heap_release(HEAP_MAIL, pw);
    if (!why)
        why = mail_store_mark(j->who, &j->to, j->from.uid);
    if (!why)
        why = mail_store_add(a);
    keyprov_wipe(a, sizeof(*a));
    heap_release(HEAP_MAIL, a);
    (void)sh;
    return why;
}

void mail_owner_cmd(shell_t *sh, const char *spec, const char *user) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "mail owner");
        return;
    }
    mail_ref_t from;
    const char *why = mail_ref_resolve(sh, spec, &from);
    int uid = why ? -1 : files_user_uid(user);
    if (!why && uid < 0)
        why = "no such user";
    if (why) {
        shell_eprintf(sh, "mail owner: %s: %s\n", why ? spec : user, why);
        shell_job_failed(sh);
        return;
    }
    if (from.uid == (uint16_t)uid) {
        shell_eprintf(sh, "mail owner: %s: that user's already\n", spec);
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh)) {
        shell_job_failed(sh);
        return;
    }
    char no[128];
    if (mail_account_admission(no, sizeof(no))) {
        shell_eprintf(sh, "mail owner: %s\n", no);
        shell_job_failed(sh);
        return;
    }
    if (!mail_lock_take()) {
        shell_eprintf(sh, "mail owner: busy: a mail command is running in another shell\n");
        shell_job_failed(sh);
        return;
    }
    // Embeds a directory handle: the file system's own class (fs.h FS_HEAP_FILES)
    owner_job_t *j = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*j));
    if (!j) {
        mail_lock_release();
        shell_eprintf(sh, "mail owner: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    j->sh = sh;
    j->who = files_cred(sh);
    j->from = from;
    snprintf(j->spec, sizeof(j->spec), "%s", spec);
    why = mail_ref_make((uint16_t)uid, from.name, &j->to);
    if (!why)
        why = prepare(sh, j);
    if (why) {
        shell_eprintf(sh, "mail owner: %s: %s\n", spec, why);
        finish(sh, j, NULL, false);
        return;
    }
    j->fresh = true;
    shell_run_job(sh, owner_step, j);
}
