// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See stage.h. docs/design/fs-layout.md §4.

#include "files/stage.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs_backend.h"

// The sweep's work per directory and mount is bounded, so a directory full of leftovers (/var/tmp
// is writable from SSH) can't hold a mount near the watchdog; the rest waits for the next mount.
// It removes at most REMOVE_MAX files, each found by a scan that stops at the first one and
// reads at most ENTRIES_MAX entries (#555).
#define REMOVE_MAX  16
#define ENTRIES_MAX 512

// <n>: a counter. The one state stage.c keeps of its own (ext4.md §4.6 rule 7 puts the rest in
// the caller's stage_t): it is shared by design, since a name has to differ from every other
// stage's, whoever's, and a counter that started again with each stage_t would try the names of
// every stage still open first. It is only a hint: .new is opened only if new (FS_O_EXCL), so
// two stages that ever read the same value (two cores, later) can't share a name: the second's
// open says FS_EXIST and it tries the next one.
static unsigned next_name;

// Is `path` `dir` or below it (by its bytes, as the card compares names)?
static bool under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == '/' || path[n] == '\0');
}

_Static_assert(sizeof(CARD_VAR_TMP) == sizeof("/var/tmp"), "stage_user_dir() names /var/tmp");

bool stage_dir_for(const fs_cred_t *who, const char *target, char *out, size_t cap) {
    const char *dir = NULL;             // NULL with `own`: the stager's /var/tmp/<uid>
    bool own = false;
    if (under(target, CARD_SYS_TMP) || under(target, CARD_CONF_TMP) || under(target, CARD_VAR_TMP))
        return false;                   // never a staged file's target
    if (under(target, CARD_SYS) && strlen(target) > strlen(CARD_SYS))
        dir = CARD_SYS_TMP;
    else if (under(target, CARD_CONF) && strlen(target) > strlen(CARD_CONF))
        dir = CARD_CONF_TMP;
    else if ((under(target, CARD_MAIL) && strlen(target) > strlen(CARD_MAIL)) ||
             (under(target, CARD_LUA) && strlen(target) > strlen(CARD_LUA)))
        own = true;
    if (!dir && !own)
        return false;
    if (out && cap) {
        if (own)
            stage_user_dir(who, out, cap);
        else
            snprintf(out, cap, "%s", dir);
    }
    return true;
}

// What is at `path`: FS_OK and its kind, or why not. The fs_stat_t (296 bytes) is this frame's
// alone, not its callers', which go on to deeper calls (a rename, an open) after it.
static __attribute__((noinline)) fs_err_t kind_at(const fs_cred_t *who, const char *path,
                                                  uint8_t *kind, uint16_t *mode) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    if (mode)
        *mode = err == FS_OK ? st.mode : 0;
    return err;
}

// The fs_stat_t (296 bytes) is this frame's alone, not its callers'.
__attribute__((noinline)) fs_err_t stage_user_dir_check(const fs_cred_t *who, const char *dir) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, dir, &st);
    if (err != FS_OK)
        return err;
    uint16_t uid = fs_cred_is_root(who) ? 0 : who->uid;
    if (st.kind != FS_KIND_DIR || st.uid != uid || (st.mode & 0777u) != 0700u)
        return FS_ACCES;
    return FS_OK;
}

// Make `dir` and its parents as `who`; one that exists is fine, a file in the way isn't
// (FS_EXIST, its path in `where` if that isn't NULL: #555, F068). A directory that is there is
// FS_EXIST from the backend before any test of rights; FS_ACCES is a refusal of the layer's own.
// `dir` is a staging directory or one of the layout's, so STAGE_WHERE_MAX holds it: the frame
// stays small under kind_at()'s.
// `last`: the flags the last directory is made with (FS_O_PRIVATE for a user's staging directory).
static fs_err_t make_dirs(const fs_cred_t *who, const char *dir, unsigned last, char *where,
                          size_t cap) {
    char p[STAGE_WHERE_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof(p))
        return FS_INVAL;
    for (size_t i = 1; i <= len; i++) {
        if (dir[i] != '/' && dir[i] != '\0')
            continue;
        memcpy(p, dir, i);
        p[i] = '\0';
        fs_err_t err = fs_mkdir_flags(who, p, i == len ? last : 0);
        fs_err_t r = FS_OK;
        if (err == FS_EXIST || err == FS_ACCES) {
            uint8_t kind;
            fs_err_t found = kind_at(who, p, &kind, NULL);
            if (found == FS_OK && kind != FS_KIND_DIR)
                r = FS_EXIST;          // a file where the directory goes
            else if (err == FS_ACCES && found != FS_OK)
                r = err;
        } else if (err != FS_OK) {
            r = err;
        }
        if (r != FS_OK) {
            if (where && cap)
                snprintf(where, cap, "%s", p);
            return r;
        }
    }
    return FS_OK;
}

static void set_path(char *out, size_t cap, const char *tmp, const char *name, const char *ext) {
    snprintf(out, cap, "%s/%s%s", tmp, name, ext);
}

// The card changed since stage_open(): unmounted, or mounted again (#446).
static bool card_changed(const stage_t *s) {
    fs_card_t now = fs_card_id();           // 0: none mounted
    return !now || now != s->card;
}

// Close .new if it is open, and give back the files hold taken when it opened (#849). Once only:
// `open` goes false. On a changed card the layer says the old handle is stale (FS_STALE) and
// files_release() of the old card's hold changes nothing (files/holds.h).
static fs_err_t close_new(stage_t *s) {
    if (!s->open)
        return FS_STALE;
    fs_err_t r = fs_close(&s->f);
    s->open = false;
    files_release(s->hold);
    return r;
}

// Where a user's directory is made before it has its owner: a root-only place, one name.
#define NEW_DIR CARD_CONF_TMP "/new-dir"

fs_err_t stage_make_user_dir(const char *path, uint16_t uid, uint16_t gid) {
    fs_err_t err = fs_mkdir_flags(&FS_SYSTEM, NEW_DIR, FS_O_PRIVATE);
    if (err == FS_EXIST) {                      // left by a reset
        err = fs_remove(&FS_SYSTEM, NEW_DIR);
        if (err == FS_OK)
            err = fs_mkdir_flags(&FS_SYSTEM, NEW_DIR, FS_O_PRIVATE);
    }
    if (err != FS_OK)
        return err;
    err = fs_set_owner(&FS_SYSTEM, NEW_DIR, uid, gid);
    if (err == FS_OK)
        err = fs_rename(&FS_SYSTEM, NEW_DIR, path, 0);
    if (err != FS_OK)
        fs_remove(&FS_SYSTEM, NEW_DIR);
    return err;
}

// A user's staging directory /var/tmp/<uid>, made if it is missing (the mount and `user add`
// make it with the home, §5): /var/tmp is root's, so the firmware makes it, a path it named itself
// from the uid, private and given to the user. One that is there is left alone: whose it is is
// stage_user_dir_check()'s to say.
static fs_err_t make_own_dir(const fs_cred_t *who, const char *dir) {
    uint8_t kind;
    fs_err_t r = kind_at(&FS_SYSTEM, dir, &kind, NULL);
    if (r != FS_NOENT && r != FS_NOPATH)
        return r;
    if (fs_cred_is_root(who))
        return make_dirs(&FS_SYSTEM, dir, FS_O_PRIVATE, NULL, 0);
    // Both places are the layout's, and there on a card that has been mounted as it should.
    r = make_dirs(&FS_SYSTEM, CARD_VAR_TMP, 0, NULL, 0);
    if (r == FS_OK)
        r = make_dirs(&FS_SYSTEM, CARD_CONF, 0, NULL, 0);
    if (r == FS_OK)
        r = make_dirs(&FS_SYSTEM, CARD_CONF_TMP, FS_O_PRIVATE, NULL, 0);
    if (r == FS_OK)
        r = stage_make_user_dir(dir, who->uid, who->gid);
    return r == FS_EXIST ? FS_OK : r;           // there now: stage_user_dir_check() says whose
}

fs_err_t stage_user_dir_make(const fs_cred_t *who) {
    char dir[24];
    stage_user_dir(who, dir, sizeof(dir));
    return make_own_dir(who, dir);
}

fs_err_t stage_open(stage_t *s, const fs_cred_t *who, const char *target) {
    memset(s, 0, sizeof(*s));
    s->who = *who;
    s->card = fs_card_id();
    if (!stage_dir_for(who, target, s->tmp, sizeof(s->tmp)) || strlen(target) >= sizeof(s->target))
        return FS_INVAL;
    snprintf(s->target, sizeof(s->target), "%s", target);
    // A user's own staging directory is theirs and private (permissions.md §5); the mount makes
    // it with the home, and a stage makes it if it is missing.
    bool own = !strncmp(s->tmp, CARD_VAR_TMP "/", sizeof(CARD_VAR_TMP));
    fs_err_t r = own ? make_own_dir(&s->who, s->tmp) : make_dirs(&s->who, s->tmp, 0, NULL, 0);
    if (r != FS_OK)
        return r;
    if (own) {                          // made by someone else first: not ours to write into
        r = stage_user_dir_check(&s->who, s->tmp);
        if (r != FS_OK)
            return r;
    }
    char p[48];
    for (int tries = 0; tries < 64; tries++) {
        snprintf(s->name, sizeof(s->name), "%08x", ++next_name);
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        // Private while it is written; its mode comes at the commit (permissions.md §5).
        fs_err_t err = fs_open(&s->f, &s->who, p,
                               FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
        if (err == FS_EXIST)
            continue;                   // taken (next_name above): the next one
        if (err == FS_OK) {
            s->open = true;
            s->hold = files_hold();
        }
        return err;
    }
    return FS_EXIST;
}

void stage_new_path(const stage_t *s, char *out, size_t cap) {
    set_path(out, cap, s->tmp, s->name, ".new");
}

fs_err_t stage_close(stage_t *s) {
    if (s->closed)
        return FS_OK;
    fs_err_t r = close_new(s);
    if (card_changed(s))
        return FS_STALE;                    // .new's name is another card's now: left alone
    if (r != FS_OK) {
        char p[48];
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        fs_remove(&s->who, p);
        return r;
    }
    s->closed = true;
    return FS_OK;
}

void stage_abort(stage_t *s) {
    char p[48];
    close_new(s);
    s->closed = false;
    if (card_changed(s))
        return;                             // .new's name is another card's now: left alone
    set_path(p, sizeof(p), s->tmp, s->name, ".new");
    fs_remove(&s->who, p);
}

// .new onto the target by one rename: with FS_RENAME_REPLACE when the target is there, which
// moves the old file out to the backend's removal directory in the same transaction (ext4.md
// §5.2, patch 3), so a cut leaves the old file or the new one at the target; the backend removes
// the old file after, or at the next mount. Without a target a plain rename, which can't take a
// file made since the look: FS_EXIST.
static fs_err_t commit(stage_t *s, bool may_replace) {
    char pnew[48];
    set_path(pnew, sizeof(pnew), s->tmp, s->name, ".new");
    if (card_changed(s)) {
        close_new(s);                       // the hold goes, whatever the caller does next
        return FS_STALE;                    // no step on another card's names
    }
    fs_err_t r = stage_close(s);            // .new complete
    if (r != FS_OK)
        return r;
    s->closed = false;
    const fs_cred_t *who = &s->who;
    uint8_t at;
    r = kind_at(who, s->target, &at, NULL);
    bool replace = r == FS_OK;
    if (replace && (at == FS_KIND_DIR || !may_replace))
        r = FS_EXIST;                  // a directory in the way, or a file not to be replaced
    else if (r == FS_NOENT)
        r = FS_OK;
    // The mode of the regular file it replaces (a link's 0777 is not a file's), or a new file's.
    // Failing, nothing is renamed: the target stays as it was and the .new is removed.
    if (r == FS_OK)
        r = fs_take_mode(who, pnew, s->target, FS_MODE_FILE);
    if (r == FS_OK)
        r = fs_rename(who, pnew, s->target, replace ? FS_RENAME_REPLACE : 0);
    if (r != FS_OK)
        fs_remove(who, pnew);
    return r;
}

fs_err_t stage_commit(stage_t *s) {
    return commit(s, true);
}

fs_err_t stage_commit_new(stage_t *s) {
    return commit(s, false);
}

// The layout of permissions.md §5 (fs-layout.md §2), in the order it is made: a parent before
// its children. `made`: stage_make_layout() makes it; the top and lost+found it only narrows.
static const stage_layout_t layout[] = {
    { "/", 0755, false },
    { CARD_HOME, 0755, true },
    { CARD_ROOT_HOME, 0700, true },
    { CARD_SYS, 0755, true },
    { CARD_SYS_BIN, 0755, true },
    { CARD_LOG_DIR, 0700, true },
    { CARD_MAN_DIR, 0755, true },
    { CARD_TZ_DIR, 0755, true },
    { CARD_SYS_TMP, 0700, true },
    { CARD_VAR, 0755, true },
    { CARD_CONF, 0755, true },
    { CARD_TLS_DIR, 0755, true },
    { CARD_MAIL_ACCOUNTS, 0700, true },
    { CARD_CONF_TMP, 0700, true },
    { CARD_MAIL, 0755, true },
    { CARD_BIN, 0755, true },
    { CARD_APPS, 0755, true },
    { CARD_LIB, 0755, true },
    { CARD_WWW, 0755, true },
    { CARD_LUA, 0755, true },
    { CARD_LUA_LIB, 0755, true },
#if SOS_HAVE_PYTHON
    { CARD_PYTHON, 0755, true },
    { CARD_PYTHON_LIB, 0755, true },
#endif
    { CARD_USER_MAN, 0755, true },
    { CARD_INBOX, 01777, true },
    { CARD_VAR_TMP, 0755, true },
    { CARD_LOST_FOUND, 0700, false },
};
#define FITS(d) _Static_assert(sizeof(d) <= STAGE_WHERE_MAX, d " is longer than STAGE_WHERE_MAX")
FITS(CARD_HOME); FITS(CARD_ROOT_HOME); FITS(CARD_SYS_BIN); FITS(CARD_LOG_DIR); FITS(CARD_MAN_DIR); FITS(CARD_TZ_DIR); FITS(CARD_SYS_TMP);
FITS(CARD_TLS_DIR); FITS(CARD_MAIL_ACCOUNTS); FITS(CARD_CONF_TMP);
FITS(CARD_BIN); FITS(CARD_APPS); FITS(CARD_LIB); FITS(CARD_WWW); FITS(CARD_LUA_LIB); FITS(CARD_USER_MAN); FITS(CARD_INBOX); FITS(CARD_VAR_TMP);
FITS(CARD_LOST_FOUND); FITS(CARD_PYTHON_LIB);
#undef FITS

const stage_layout_t *stage_layout(size_t *n) {
    *n = sizeof(layout) / sizeof(layout[0]);
    return layout;
}

fs_err_t stage_put_right(const fs_cred_t *who, const char *path, unsigned mode, uint16_t uid,
                         bool *changed) {
    fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*st));
    if (!st)
        return FS_NOMEM;
    if (changed)
        *changed = false;
    fs_err_t err = fs_stat(who, path, st);
    if (err == FS_OK && st->kind != FS_KIND_DIR)
        err = FS_EXIST;
    if (err == FS_OK && (st->uid != uid || st->gid != uid)) {
        err = fs_set_owner(who, path, uid, uid);
        if (err == FS_OK && changed)
            *changed = true;
    }
    if (err == FS_OK && (st->mode & 07777u) != mode) {
        err = fs_set_mode(who, path, mode);
        if (err == FS_OK && changed)
            *changed = true;
    }
    heap_release(HEAP_FILES, st);
    return err;
}

// --- the runtimes' gates (groups.md §5) -------------------------------------------------------

static const stage_gate_t gates[] = {
    { "lua", CARD_GATE_LUA, 0755 },
#if SOS_HAVE_NATIVE
    { "native", CARD_GATE_NATIVE, 0700 },
#endif
#if SOS_HAVE_PYTHON
    { "python", CARD_GATE_PYTHON, 0700 },
#endif
};
_Static_assert(sizeof(CARD_GATE_NATIVE) <= STAGE_WHERE_MAX && sizeof(CARD_GATE_PYTHON) <= STAGE_WHERE_MAX,
               "STAGE_WHERE_MAX holds every gate");

const stage_gate_t *stage_gates(size_t *n) {
    *n = sizeof(gates) / sizeof(gates[0]);
    return gates;
}

const stage_gate_t *stage_gate_find(const char *name) {
    for (size_t i = 0; name && i < sizeof(gates) / sizeof(gates[0]); i++)
        if (!strcmp(gates[i].name, name))
            return &gates[i];
    return NULL;
}

static bool absent(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH;
}

// A gate that isn't there: an empty file, private while it is made and given its mode at the end.
// Whatever fails after the file exists removes it again.
static fs_err_t gate_make(const fs_cred_t *who, const stage_gate_t *g) {
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f)
        return FS_NOMEM;
    fs_err_t err = fs_open(f, who, g->path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err == FS_OK) {
        fs_err_t closed = fs_close(f);
        err = fs_set_owner(who, g->path, 0, 0);
        if (err == FS_OK)
            err = fs_set_mode(who, g->path, g->mode);
        if (err == FS_OK)
            err = closed;
        if (err != FS_OK)
            fs_remove(who, g->path);
    }
    heap_release(HEAP_FILES, f);
    return err;
}

fs_err_t stage_gate_put(const fs_cred_t *who, const stage_gate_t *g, bool reset,
                        stage_gate_done_t *done) {
    if (done)
        *done = STAGE_GATE_KEPT;
    fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*st));
    if (!st)
        return FS_NOMEM;
    fs_err_t err = fs_stat(who, g->path, st);
    if (absent(err)) {
        err = gate_make(who, g);
        if (err == FS_OK && done)
            *done = STAGE_GATE_MADE;
    } else if (err == FS_OK && st->kind != FS_KIND_FILE) {
        err = FS_EXIST;
    } else if (err == FS_OK && reset) {
        bool changed = false;
        if (st->uid != 0 || st->gid != 0) {
            err = fs_set_owner(who, g->path, 0, 0);
            changed = true;
        }
        if (err == FS_OK && (st->mode & 07777u) != g->mode) {
            err = fs_set_mode(who, g->path, g->mode);
            changed = true;
        }
        if (err == FS_OK && changed && done)
            *done = STAGE_GATE_RESET;
    }
    heap_release(HEAP_FILES, st);
    return err;
}

bool stage_gate_allows(const fs_cred_t *starter, const stage_gate_t *g, fs_err_t *why) {
    if (why)
        *why = FS_OK;
    // No card, or one that isn't adopted: no gate to read, and a gate is only ever read from the
    // card. Closed to all but root (§5.2), whatever the default.
    fs_err_t err = FS_NOCARD;
    uint16_t uid = 0, gid = 0;
    unsigned mode = 0;
    if (fs_card_owners() == FS_OWNERS_OURS) {
        fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*st));
        err = st ? fs_stat(&FS_SYSTEM, g->path, st) : FS_NOMEM;
        if (err == FS_OK && st->kind != FS_KIND_FILE)
            err = FS_EXIST;
        if (err == FS_OK) {
            uid = st->uid;
            gid = st->gid;
            mode = st->mode & 07777u;
        }
        if (st)
            heap_release(HEAP_FILES, st);
    }
    // Missing (the next mount makes it), not a file, a read error, or the card gone between the
    // two questions: closed to everyone but root, and why.
    if (err != FS_OK) {
        if (why)
            *why = err;
        return fs_cred_is_root(starter);
    }
    return fs_access_ok(starter, uid, gid, mode, false, FS_ACC_X);
}

fs_err_t stage_make_layout(const fs_cred_t *who, char *where, size_t cap) {
    if (where && cap)
        where[0] = '\0';
    for (size_t i = 0; i < sizeof(layout) / sizeof(layout[0]); i++) {
        const stage_layout_t *l = &layout[i];
        fs_err_t r = l->made ? make_dirs(who, l->path, 0, where, cap) : FS_OK;
        if (r == FS_OK) {
            r = stage_put_right(who, l->path, l->mode, 0, NULL);
            if (!l->made && (r == FS_NOENT || r == FS_NOPATH))
                r = FS_OK;              // no lost+found (the card in memory has none)
        }
        if (r != FS_OK) {
            if (where && cap && !where[0])
                snprintf(where, cap, "%s", l->path);
            return r;
        }
    }
    // The gates, in the directories just made: new ones at their defaults, those there as they are.
    for (size_t i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
        fs_err_t r = stage_gate_put(who, &gates[i], false, NULL);
        if (r != FS_OK) {
            if (where && cap)
                snprintf(where, cap, "%s", gates[i].path);
            return r;
        }
    }
    return FS_OK;
}

// --- the sweep ------------------------------------------------------------------------------

// The sweep's memory, on the heap for the length of a sweep: mount can run from any shell's
// command, deep in its stack, so the sweep keeps its frames small (the directory handle too).
typedef struct {
    fs_cred_t who;                      // the sweep's: every name it removes, as this
    fs_dir_t d;
    fs_stat_t st;
    char path[STAGE_PATH_MAX + 32];
} sweep_t;

static void say(stage_say_fn fn, void *arg, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void say(stage_say_fn fn, void *arg, const char *fmt, ...) {
    if (!fn)
        return;
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fn(line, arg);
}

// The first file in `dir`, its path into w->path: FS_OK and true; FS_OK and false if there is
// none in the first ENTRIES_MAX entries, or the directory can't be opened (none: nothing to
// sweep); or the error a read met. Directories are left: nothing of a stage's is one.
static fs_err_t next_file(sweep_t *w, const char *dir, unsigned skip, bool *found) {
    fs_stat_t *st = &w->st;
    *found = false;
    if (fs_opendir(&w->d, &w->who, dir) != FS_OK)
        return FS_OK;
    fs_err_t err = FS_OK;
    for (unsigned read = 0; !*found && read < ENTRIES_MAX; read++) {
        if ((err = fs_readdir(&w->d, st)) != FS_OK || !st->name[0])
            break;
        if (st->kind == FS_KIND_DIR)
            continue;
        if (skip) {                     // a file the sweep couldn't remove this mount
            skip--;
            continue;
        }
        snprintf(w->path, sizeof(w->path), "%s/%s", dir, st->name);
        *found = true;
    }
    fs_closedir(&w->d);
    return err;
}

// Empty one staging directory, a file at a time: what it holds is a stage's .new that a reset
// cut short, or what an image from before the replace by one rename left (a .new, a .dst
// record, a .old), or anything else put there. Nothing in it is acted on: a commit is one
// rename, so the target already holds the old file or the new one.
//
// A file it may not remove (a refusal other than the card's own failure) is passed over and the
// next one tried, so it doesn't hold the rest back at every mount; a failing card (FS_IO, FS_ROFS)
// ends the directory for this mount. REMOVE_MAX tries a directory, removed or not.
static unsigned sweep_dir(sweep_t *w, const char *dir, stage_say_fn fn, void *arg) {
    unsigned removed = 0, skipped = 0;
    for (unsigned tries = 0; tries < REMOVE_MAX; tries++) {
        bool found;
        fs_err_t err = next_file(w, dir, skipped, &found);
        if (err != FS_OK)
            say(fn, arg, "staging: %s can't be read; left for the next mount", dir);
        if (err != FS_OK || !found)
            break;
        err = fs_remove(&w->who, w->path);
        if (err == FS_OK)
            removed++;
        else if (err == FS_IO || err == FS_ROFS)
            break;
        else
            skipped++;
    }
    return removed;
}

// The sweep of `n` directories as `who`.
static unsigned sweep(const fs_cred_t *who, const char *const *dirs, unsigned n, stage_say_fn fn,
                      void *arg) {
    // Small (624 B): stays in SRAM, not worth the pool (psram.md §5)
    sweep_t *w = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*w));
    if (!w) {
        if (fn)
            fn("staging: out of memory; the sweep waits for the next mount", arg);
        return 0;
    }
    w->who = *who;
    unsigned removed = 0;
    for (unsigned i = 0; i < n; i++)
        removed += sweep_dir(w, dirs[i], fn, arg);
    heap_release(HEAP_FILES, w);
    return removed;
}

unsigned stage_sweep(const fs_cred_t *who, stage_say_fn fn, void *arg) {
    static const char *const dirs[] = { CARD_SYS_TMP, CARD_CONF_TMP, CARD_VAR_TMP };
    return sweep(who, dirs, 3, fn, arg);
}

unsigned stage_sweep_dir(const fs_cred_t *who, const char *dir, stage_say_fn fn, void *arg) {
    return sweep(who, &dir, 1, fn, arg);
}
