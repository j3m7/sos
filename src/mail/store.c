// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card (see store.h), through the file layer (src/fs). They are the
// board's settings, in /var/conf, one directory per owner (mail/mailpath.h), root's and private
// (0700). Their writes (`mail add`, `mail remove`, `mail sent` of the account's owner, and root's
// `mail owner`) and their reads are SOS's own, of its settings for the mail service, so they go as
// FS_SYSTEM, as tls reads its roots: a path is the resolver's (the owner's uid, a checked name),
// never one a user typed, and which account a command may name is decided before it gets here
// (mail_ref_resolve()). The file is then given to its owner. The layer's results are worded by
// fs_strerror().

#include "mail/store.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"

// /var/conf/mail/65535/ + a name + ".new": always shorter than this.
#define PATH_MAX_ACCT 48

_Static_assert(sizeof(CARD_MAIL_ACCOUNTS) - 1 + 1 + 5 + 1 + MAIL_NAME_MAX + 4 < PATH_MAX_ACCT,
               "paths fit");

static bool account_path(char out[PATH_MAX_ACCT], const mail_ref_t *ref, const char *suffix) {
    if (!mail_path(MAIL_P_ACCOUNT, ref, NULL, out, PATH_MAX_ACCT))
        return false;
    size_t n = strlen(out);
    return n + strlen(suffix) < PATH_MAX_ACCT && (memcpy(out + n, suffix, strlen(suffix) + 1), true);
}

const char mail_store_oom[] = "out of memory";

// An account file's text (with the sealed secret): on the heap for one call, wiped when given back.
#define TEXT_SIZE (MAIL_ACCOUNT_FILE_MAX + 1)

static char *text_take(void) {
    // DMA target: fs_read's buffer (psram.md §3.2); wiped (§3.3). 1 KB, given back before the call
    // returns, so no reserve kept: a command short of memory then gets as far as its admission,
    // which says what it needs (#1106).
    return heap_alloc_in(HEAP_MAIL, HEAP_INTERNAL, TEXT_SIZE);
}

static void text_give(char *text) {
    if (text) {
        keyprov_wipe(text, TEXT_SIZE);
        heap_release(HEAP_MAIL, text);
    }
}

const char *mail_store_load(const mail_ref_t *ref, mail_account_t *a) {
    memset(a, 0, sizeof(*a));
    if (!mail_name_ok(ref->name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (!sdcard_mount(NULL))
        return "no SD card";
    char path[PATH_MAX_ACCT];
    if (!account_path(path, ref, ""))
        return "the account's path doesn't fit";
    fs_file_t f;                            // where the FIL was
    fs_err_t rc = fs_open(&f, &FS_SYSTEM, path, FS_O_READ);
    if (rc == FS_NOENT || rc == FS_NOPATH || rc == FS_NOTDIR)
        return "no such account";
    if (rc != FS_OK)
        return fs_strerror(rc);
    char *text = text_take();
    if (!text) {
        fs_close(&f);
        return mail_store_oom;
    }
    size_t got = 0;
    rc = fs_read(&f, text, TEXT_SIZE, &got);
    fs_close(&f);
    const char *err = rc != FS_OK                  ? fs_strerror(rc)
                      : got > MAIL_ACCOUNT_FILE_MAX ? "larger than an account file"
                                                    : mail_account_parse(ref->uid, ref->name, text,
                                                                         got, a);
    text_give(text);
    return err;
}

// Whether something is at `path`. The fs_stat_t (296 bytes) is this frame's alone, not its
// callers' (mail_store_add() goes on to write).
static __attribute__((noinline)) bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

bool mail_store_exists(const mail_ref_t *ref) {
    char path[PATH_MAX_ACCT];
    return mail_name_ok(ref->name) && sdcard_mount(NULL) && account_path(path, ref, "") &&
           there(path);
}

// The directory /var/conf/mail/<uid> and the one above it, root's and private (0700): the
// account's file is read by the firmware alone (permissions.md §5).
static const char *make_dirs(uint16_t uid) {
    char dir[PATH_MAX_ACCT];
    if (!mail_dir_conf(uid, dir, sizeof(dir)))
        return "the account's path doesn't fit";
    const char *paths[2] = {CARD_MAIL_ACCOUNTS, dir};
    for (unsigned i = 0; i < 2; i++) {
        fs_err_t rc = fs_mkdir_flags(&FS_SYSTEM, paths[i], FS_O_PRIVATE);
        if (rc != FS_OK && rc != FS_EXIST)
            return fs_strerror(rc);
    }
    return NULL;
}

// The file at `path` is the account's owner's (permissions.md §9): given to it by the system, as
// the directory above is root's and shuts it from everyone else.
static fs_err_t give_to_owner(const char *path, uint16_t uid) {
    return uid == 0 ? FS_OK : fs_set_owner(&FS_SYSTEM, path, uid, uid);
}

const char *mail_store_add(const mail_account_t *a) {
    mail_ref_t ref;
    const char *err = mail_ref_make(a->owner, a->name, &ref);
    if (err)
        return err;
    char *text = text_take();
    if (!text)
        return mail_store_oom;
    size_t n = mail_account_format(a, text, TEXT_SIZE);
    if (n == 0) {
        text_give(text);
        return "the account isn't complete";
    }
    char path[PATH_MAX_ACCT], tmp[PATH_MAX_ACCT];
    if (!account_path(path, &ref, "") || !account_path(tmp, &ref, ".new"))
        err = "the account's path doesn't fit";
    else if (!sdcard_mount(NULL))
        err = "no SD card";
    else if (mail_store_exists(&ref))
        err = "the account exists (mail remove it first)";
    else if ((err = make_dirs(ref.uid)) == NULL) {
        fs_remove(&FS_SYSTEM, tmp);             // a cut write's leftover
        fs_file_t f;                            // where the FIL was
        fs_err_t rc = fs_open(&f, &FS_SYSTEM, tmp, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
        size_t wrote = 0;
        if (rc == FS_OK) {
            rc = fs_write(&f, text, n, &wrote);
            fs_err_t rc_close = fs_close(&f);
            if (rc == FS_OK)
                rc = rc_close;
            if (rc == FS_OK && wrote != n)
                rc = FS_NOSPC;                  // card full
            if (rc == FS_OK)
                rc = give_to_owner(tmp, ref.uid);
            if (rc == FS_OK)
                rc = fs_rename(&FS_SYSTEM, tmp, path, 0);
            if (rc != FS_OK)
                fs_remove(&FS_SYSTEM, tmp);
        }
        if (rc != FS_OK)
            err = fs_strerror(rc);
    }
    text_give(text);
    return err;
}

const char *mail_store_set_sent(const mail_ref_t *ref, bool append, bool *changed) {
    *changed = false;
    // Wiped (psram.md §3.3), so SRAM; its stage's handle is no DMA target (fs.h FS_HEAP_FILES).
    struct {
        mail_account_t a;                   // with the sealed secret: wiped below
        stage_t st;                         // its file's buffer, the account's text: the same
    } *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return mail_store_oom;
    char *text = NULL;                      // taken after the load: one text block at a time
    const char *err = mail_store_load(ref, &w->a);
    if (err == NULL && w->a.sent_append != append && !(text = text_take()))
        err = mail_store_oom;
    if (err == NULL && w->a.sent_append != append) {
        w->a.sent_append = append;
        size_t n = mail_account_format(&w->a, text, TEXT_SIZE);
        char path[PATH_MAX_ACCT];
        // mail sent: the account's owner's, and root's (mail_cmd.c); the file is the system's.
        if (n == 0 || !account_path(path, ref, "")) {
            err = "the account isn't complete";
        } else {
            fs_err_t rc = stage_open(&w->st, &FS_SYSTEM, path);
            size_t wrote = 0;
            if (rc == FS_OK) {
                rc = fs_write(&w->st.f, text, n, &wrote);
                if (rc == FS_OK && wrote != n)
                    rc = FS_NOSPC;          // card full
                if (rc == FS_OK)
                    rc = stage_commit(&w->st);
                else
                    stage_abort(&w->st);
            }
            if (rc == FS_OK)
                rc = give_to_owner(path, ref->uid);
            if (rc != FS_OK)
                err = fs_strerror(rc);
            else
                *changed = true;
        }
    }
    text_give(text);
    keyprov_wipe(w, sizeof(*w));
    heap_release(HEAP_MAIL, w);
    return err;
}

const char *mail_store_remove(const mail_ref_t *ref) {
    if (!mail_name_ok(ref->name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (!sdcard_mount(NULL))
        return "no SD card";
    char path[PATH_MAX_ACCT];
    if (!account_path(path, ref, ""))
        return "the account's path doesn't fit";
    fs_err_t rc = fs_remove(&FS_SYSTEM, path);
    if (rc == FS_NOENT || rc == FS_NOPATH || rc == FS_NOTDIR)
        return "no such account";
    return rc == FS_OK ? NULL : fs_strerror(rc);
}

// --- an account arriving ---------------------------------------------------------------------------

const char *mail_store_mark(const fs_cred_t *who, const mail_ref_t *to, uint16_t from_uid) {
    char path[PATH_MAX_ACCT], text[8];
    if (!account_path(path, to, ".from"))
        return "the account's path doesn't fit";
    const char *err = make_dirs(to->uid);
    if (err)
        return err;
    snprintf(text, sizeof(text), "%u\n", (unsigned)from_uid);
    fs_file_t f;
    fs_err_t rc = fs_open(&f, who, path,
                          FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_PRIVATE);
    size_t wrote = 0;
    if (rc == FS_OK) {
        rc = fs_write(&f, text, strlen(text), &wrote);
        fs_err_t rc_close = fs_close(&f);
        rc = rc != FS_OK ? rc : rc_close;
    }
    return rc == FS_OK ? NULL : fs_strerror(rc);
}

bool mail_store_marked(const mail_ref_t *to, uint16_t *from_uid) {
    char path[PATH_MAX_ACCT], text[8] = "";
    if (!account_path(path, to, ".from") || !sdcard_mount(NULL))
        return false;
    fs_file_t f;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return false;
    size_t got = 0;
    fs_err_t rc = fs_read(&f, text, sizeof(text) - 1, &got);
    fs_close(&f);
    text[got] = '\0';
    char *nl = strchr(text, '\n');
    if (rc != FS_OK || !nl || nl[1])
        return false;
    *nl = '\0';
    return mail_uid_name(text, from_uid);
}

const char *mail_store_unmark(const fs_cred_t *who, const mail_ref_t *to) {
    char path[PATH_MAX_ACCT];
    if (!account_path(path, to, ".from"))
        return "the account's path doesn't fit";
    fs_err_t rc = fs_remove(who, path);
    return rc == FS_OK || rc == FS_NOENT ? NULL : fs_strerror(rc);
}

// --- the shape of the store ----------------------------------------------------------------------

static bool missing(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH;      // a file where a directory goes is not
}

// The entry after *pos in `dir` into w->ent (name "" at the end), the place after it into *pos.
// The directory is open only while it is read. FS_OK, or why not (a directory that isn't there is
// an empty one).
static fs_err_t next_entry(mail_store_walk_t *w, const char *dir, uint64_t *pos) {
    w->ent.name[0] = '\0';
    fs_err_t err = fs_opendir(&w->d, &FS_SYSTEM, dir);
    if (err != FS_OK)
        return missing(err) ? FS_OK : err;
    if (*pos)
        err = fs_dir_seek(&w->d, *pos);
    if (err == FS_OK)
        err = fs_readdir(&w->d, &w->ent);
    *pos = fs_dir_tell(&w->d);
    fs_closedir(&w->d);
    return err;
}

const char *mail_store_old_shape(void) {
    if (!sdcard_mount(NULL))
        return NULL;
    mail_store_walk_t *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return NULL;                            // the commands' own allocations say it
    const char *old = NULL;
    uint64_t pos = 0;
    uint16_t uid;
    // Closed: a directory that can't be read is refused, not taken for a good one.
    static char unread[96];
    fs_err_t rc;
    // An account's file at the top of /var/conf/mail, or a directory that is no uid's.
    while ((rc = next_entry(w, CARD_MAIL_ACCOUNTS, &pos)) == FS_OK && w->ent.name[0]) {
        if (w->ent.kind != FS_KIND_DIR || !mail_uid_name(w->ent.name, &uid)) {
            old = "the card's mail is in the shape from before mail was per user (an account's file "
                  "at the top of /var/conf/mail): root removes /var/conf/mail/* and /var/mail/_state "
                  "(and the old Maildirs in /var/mail), then adds the accounts again";
            break;
        }
    }
    if (!old && rc != FS_OK) {
        snprintf(unread, sizeof(unread), "the card's mail can't be checked: /var/conf/mail: %s",
                 fs_strerror(rc));
        old = unread;
    }
    pos = 0;
    // An account's state in /var/mail/_state: anything inside it.
    if (!old && (rc = next_entry(w, CARD_MAIL_OLD_STATE, &pos)) != FS_OK) {
        snprintf(unread, sizeof(unread), "the card's mail can't be checked: /var/mail/_state: %s",
                 fs_strerror(rc));
        old = unread;
    } else if (!old && w->ent.name[0])
        old = "the card's mail is in the shape from before mail was per user (/var/mail/_state "
              "isn't empty): root removes /var/conf/mail/* and /var/mail/_state (and the old "
              "Maildirs in /var/mail), then adds the accounts again";
    heap_release(HEAP_MAIL, w);
    return old;
}

// --- the walk ------------------------------------------------------------------------------------

void mail_store_walk_begin(mail_store_walk_t *w, int only) {
    memset(w, 0, sizeof(*w));
    w->only = only;
    if (only >= 0) {
        w->inside = true;
        w->uid = (uint16_t)only;
    }
}

// A `<name>.from` mark of a move in progress, or a `<name>.new` a write left: no account's.
static bool is_leftover(const char *name) {
    size_t n = strlen(name);
    return (n > 5 && !strcmp(name + n - 5, ".from")) || (n > 4 && !strcmp(name + n - 4, ".new"));
}

mail_walk_t mail_store_walk(mail_store_walk_t *w, mail_ref_t *ref, mail_account_t *a,
                            const char **err) {
    *err = NULL;
    if (!sdcard_mount(NULL)) {
        *err = "no SD card";
        return MAIL_WALK_END;
    }
    fs_err_t rc;
    if (!w->inside) {
        rc = next_entry(w, CARD_MAIL_ACCOUNTS, &w->outer);
        if (rc != FS_OK) {
            *err = fs_strerror(rc);
            return MAIL_WALK_END;
        }
        if (!w->ent.name[0])
            return MAIL_WALK_END;
        if (w->ent.kind == FS_KIND_DIR && mail_uid_name(w->ent.name, &w->uid)) {
            w->inside = true;
            w->inner = 0;
        }
        return MAIL_WALK_MORE;                  // anything else is the old shape's (checked apart)
    }
    char dir[PATH_MAX_ACCT];
    if (!mail_dir_conf(w->uid, dir, sizeof(dir))) {
        *err = "the account's path doesn't fit";
        return MAIL_WALK_END;
    }
    rc = next_entry(w, dir, &w->inner);
    if (rc != FS_OK) {
        *err = fs_strerror(rc);
        return MAIL_WALK_END;
    }
    if (!w->ent.name[0]) {
        if (w->only >= 0)
            return MAIL_WALK_END;
        w->inside = false;
        return MAIL_WALK_MORE;
    }
    if (w->ent.kind == FS_KIND_DIR || is_leftover(w->ent.name))
        return MAIL_WALK_MORE;
    memset(ref, 0, sizeof(*ref));
    ref->uid = w->uid;
    ref->who = mail_owner_cred(w->uid);
    if (!mail_name_ok(w->ent.name)) {
        snprintf(ref->name, sizeof(ref->name), "%.*s", MAIL_NAME_MAX, w->ent.name);
        *err = "not an account name";
        return MAIL_WALK_ACCOUNT;
    }
    memcpy(ref->name, w->ent.name, strlen(w->ent.name) + 1);
    *err = mail_store_load(ref, a);
    return MAIL_WALK_ACCOUNT;
}

const char *mail_store_each(int only, unsigned max, mail_store_fn fn, void *arg) {
    mail_store_walk_t *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return mail_store_oom;
    mail_store_walk_begin(w, only);
    mail_ref_t ref;
    mail_account_t a;
    const char *err = NULL, *end = NULL;
    unsigned seen = 0;
    while (seen < max) {
        mail_walk_t r = mail_store_walk(w, &ref, &a, &err);
        if (r == MAIL_WALK_END) {
            end = err;
            break;
        }
        if (r == MAIL_WALK_ACCOUNT) {
            fn(&ref, err ? NULL : &a, err, arg);
            seen++;
        }
    }
    memset(&a, 0, sizeof(a));
    heap_release(HEAP_MAIL, w);
    return end;
}
