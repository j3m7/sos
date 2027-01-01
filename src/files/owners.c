// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See owners.h. docs/design/permissions.md §5, §6.

#include "files/owners.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "fs/fs_vol.h"
#include "shell/termtext.h"

// The staging directories per uid the sweep takes a mount: more wait for the next.
#define UIDS_MAX 32

// The mount's memory, on the heap for its length: mount runs from any shell's command, deep in its
// stack (stage.c's sweep says the same).
typedef struct {
    fs_stat_t st;
    fs_dir_t d;
    char path[48];
    uint32_t uids[UIDS_MAX];
} work_t;

// A name on a card may hold any byte but '/' and NUL: what is said is one line of text, for the person and the log.
static void say(stage_say_fn fn, void *arg, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void say(stage_say_fn fn, void *arg, const char *fmt, ...) {
    if (!fn)
        return;
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    termtext_line(line, sizeof(line) - 1, line);
    fn(line, arg);
}

static bool missing(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH;
}

void owners_home(const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", CARD_HOME, name);
}

// --- /sys/owners ----------------------------------------------------------------------------

static const char hexd[] = "0123456789abcdef";

fs_err_t owners_write(const uint8_t id[OWNERS_ID_LEN]) {
    char text[2 * OWNERS_ID_LEN + 1];
    for (unsigned i = 0; i < OWNERS_ID_LEN; i++) {
        text[2 * i] = hexd[id[i] >> 4];
        text[2 * i + 1] = hexd[id[i] & 15];
    }
    text[2 * OWNERS_ID_LEN] = '\n';
    stage_t *s = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*s));
    if (!s)
        return FS_NOMEM;
    fs_err_t err = stage_open(s, &FS_SYSTEM, CARD_OWNERS);     // the firmware's: a fixed source
    if (err == FS_OK) {
        size_t put = 0;
        err = fs_write(&s->f, text, sizeof(text), &put);
        if (err == FS_OK && put != sizeof(text))
            err = FS_NOSPC;
        if (err == FS_OK)
            err = stage_commit(s);
        else
            stage_abort(s);
    }
    heap_release(HEAP_FILES, s);
    return err;
}

static int hexval(char c) {
    const char *p = c ? strchr(hexd, c) : NULL;
    return p ? (int)(p - hexd) : -1;
}

// Why the last mount couldn't read /sys/owners (FS_OK: it could, or there is none).
static fs_err_t unread;

fs_err_t owners_unread(void) {
    return unread;
}

// owners_read(), and in *why the failure that kept the file from being read: then what it says
// isn't known, and FS_OWNERS_OTHER only closes the card. A directory or a file of another shape
// under the name was read: it is no id of ours.
static fs_owners_t read_owners(const uint8_t *ours, fs_err_t *why) {
    *why = FS_OK;
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f) {
        *why = FS_NOMEM;
        return FS_OWNERS_OTHER;
    }
    char text[2 * OWNERS_ID_LEN + 2];
    size_t got = 0;
    fs_err_t err = fs_open(f, &FS_SYSTEM, CARD_OWNERS, FS_O_READ);
    if (missing(err) || err == FS_NOTDIR) {
        heap_release(HEAP_FILES, f);
        return FS_OWNERS_NONE;
    }
    if (err == FS_OK) {
        err = fs_read(f, text, sizeof(text), &got);
        fs_close(f);
    }
    heap_release(HEAP_FILES, f);
    if (err != FS_ISDIR)
        *why = err;
    // Exactly the id's 16 digits, and a newline.
    if (err != FS_OK || got != 2 * OWNERS_ID_LEN + 1 || text[2 * OWNERS_ID_LEN] != '\n' || !ours)
        return FS_OWNERS_OTHER;
    for (unsigned i = 0; i < OWNERS_ID_LEN; i++) {
        int hi = hexval(text[2 * i]), lo = hexval(text[2 * i + 1]);
        if (hi < 0 || lo < 0 || (uint8_t)(hi << 4 | lo) != ours[i])
            return FS_OWNERS_OTHER;
    }
    return FS_OWNERS_OURS;
}

fs_owners_t owners_read(const uint8_t *ours) {
    fs_err_t why;
    return read_owners(ours, &why);
}

// --- the repair -----------------------------------------------------------------------------

// Each runtime's gate (groups.md §5.2): made if missing, root's at its default mode. One that is
// there is left as it is: its owner and mode are root's choice, and a repair would undo it.
static void repair_gates(stage_say_fn fn, void *arg) {
    size_t n;
    const stage_gate_t *g = stage_gates(&n);
    for (size_t i = 0; i < n; i++) {
        stage_gate_done_t done;
        fs_err_t err = stage_gate_put(&FS_SYSTEM, &g[i], false, &done);
        if (err == FS_OK && done == STAGE_GATE_MADE)
            say(fn, arg, "owners: %s was missing: made, root's, %04o", g[i].path, g[i].mode);
        else if (err == FS_EXIST)
            say(fn, arg, "owners: %s is not a regular file: left (%s closed to all but root)",
                g[i].path, g[i].name);
        else if (err != FS_OK)
            say(fn, arg, "owners: %s can't be made: %s", g[i].path, fs_strerror(err));
    }
}

// What everybody may start, and what that loads: root may have closed it, as `sd adopt` does.
static bool may_be_closed(const char *path) {
    return !strcmp(path, CARD_BIN) || !strcmp(path, CARD_LIB);
}

// `mode` without what the directory hasn't. Its own frame: the fs_stat_t is 296 bytes.
static __attribute__((noinline)) fs_err_t no_wider(const char *path, unsigned *mode) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_SYSTEM, path, &st);
    if (err == FS_OK && st.kind == FS_KIND_DIR)
        *mode &= st.mode;
    return err;
}

// Each directory of the layout, root's at its mode: made if missing (the top and lost+found
// aren't), put right where it differs. Said for each change.
static void repair_layout(stage_say_fn fn, void *arg) {
    size_t n;
    const stage_layout_t *l = stage_layout(&n);
    for (size_t i = 0; i < n; i++) {
        bool changed = false;
        unsigned mode = l[i].mode;
        fs_err_t err = may_be_closed(l[i].path) ? no_wider(l[i].path, &mode) : FS_OK;
        if (err == FS_OK)                       // one that can't be looked at is left: it isn't opened by mistake
            err = stage_put_right(&FS_SYSTEM, l[i].path, mode, 0, &changed);
        if (missing(err) && l[i].made) {
            err = fs_mkdir(&FS_SYSTEM, l[i].path);
            if (err == FS_OK)
                err = stage_put_right(&FS_SYSTEM, l[i].path, l[i].mode, 0, NULL);
            if (err == FS_OK)
                say(fn, arg, "owners: %s was missing: made, root's, %04o", l[i].path, l[i].mode);
        } else if (changed) {
            say(fn, arg, "owners: %s put right: root's, %04o", l[i].path, mode);
        }
        if (err == FS_EXIST)
            say(fn, arg, "owners: %s is a file where the layout has a directory: left", l[i].path);
        else if (err != FS_OK && !(missing(err) && !l[i].made))
            say(fn, arg, "owners: %s can't be put right: %s", l[i].path, fs_strerror(err));
    }
    repair_gates(fn, arg);
}

// The old shape's /var/mail/_state (an account's sync state at the top of the mail tree, from
// before mail was per user, permissions.md §9) when it is empty: removed, so that a card with no
// accounts is never refused. One that isn't empty is left.
static void drop_old_state(stage_say_fn fn, void *arg) {
    fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*st));
    if (!st)
        return;
    if (fs_stat(&FS_SYSTEM, CARD_MAIL_OLD_STATE, st) == FS_OK && st->kind == FS_KIND_DIR &&
        fs_remove(&FS_SYSTEM, CARD_MAIL_OLD_STATE) == FS_OK)
        say(fn, arg, "owners: %s was empty: removed", CARD_MAIL_OLD_STATE);
    heap_release(HEAP_FILES, st);
}

// One of a user's directories (`what`: "home", "staging directory"), the user's at 0700: made if
// missing, put right if it is the user's; another's is left alone. Said for each change.
static fs_err_t user_dir(work_t *w, const char *path, uint16_t uid, const char *who,
                         const char *what, stage_say_fn fn, void *arg) {
    fs_err_t err = fs_stat(&FS_SYSTEM, path, &w->st);
    if (missing(err)) {
        if (uid)
            err = stage_make_user_dir(path, uid, uid);
        else                                    // root's own are root's from the start
            err = fs_mkdir_flags(&FS_SYSTEM, path, FS_O_PRIVATE);
        if (err == FS_OK)
            say(fn, arg, "owners: %s's %s %s made", who, what, path);
        else
            say(fn, arg, "owners: %s's %s %s can't be made: %s", who, what, path,
                fs_strerror(err));
        return err;
    }
    if (err != FS_OK) {
        say(fn, arg, "owners: %s's %s %s can't be read: %s", who, what, path, fs_strerror(err));
        return err;
    }
    if (w->st.kind != FS_KIND_DIR) {
        say(fn, arg, "owners: %s's %s %s is not a directory: left alone", who, what, path);
        return FS_EXIST;
    }
    if (w->st.uid != uid) {
        // A user removed and added again has a new uid (permissions.md §5): root decides.
        say(fn, arg, "owners: %s's %s %s is uid %u's: left alone (root's chown -R or rm -r)",
            who, what, path, (unsigned)w->st.uid);
        return FS_OK;
    }
    bool changed = false;
    err = stage_put_right(&FS_SYSTEM, path, FS_MODE_DIR_PRIVATE, uid, &changed);
    if (err != FS_OK)
        say(fn, arg, "owners: %s's %s %s can't be put right: %s", who, what, path,
            fs_strerror(err));
    else if (changed)
        say(fn, arg, "owners: %s's %s %s put right: %s's, 0700", who, what, path, who);
    return err;
}

// A user's home, mail directory (/var/mail/<uid>, permissions.md §9) and staging directory; root's
// two with uid 0: its home, /root, is the layout's (repair_layout()). The first failure.
static fs_err_t user_dirs(work_t *w, uint16_t uid, const char *name, stage_say_fn fn, void *arg) {
    fs_err_t home = FS_OK;
    if (uid) {
        owners_home(name, w->path, sizeof(w->path));
        home = user_dir(w, w->path, uid, name, "home", fn, arg);
    }
    snprintf(w->path, sizeof(w->path), "%s/%u", CARD_MAIL, (unsigned)uid);
    fs_err_t mail = user_dir(w, w->path, uid, uid ? name : "root", "mail directory", fn, arg);
    snprintf(w->path, sizeof(w->path), "%s/%u", CARD_VAR_TMP, (unsigned)uid);
    fs_err_t staging = user_dir(w, w->path, uid, uid ? name : "root", "staging directory", fn, arg);
    return home != FS_OK ? home : mail != FS_OK ? mail : staging;
}

// --- the sweep ------------------------------------------------------------------------------

// A directory's name as a number, or -1.
static long number(const char *s) {
    long v = 0;
    if (!*s || (s[0] == '0' && s[1]))
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > 99999)
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

static void sweep(work_t *w, const owners_user_t *users, unsigned n, stage_say_fn fn, void *arg) {
    stage_sweep(&FS_SYSTEM, fn, arg);
    // The staging directories per uid, listed first: none is swept while /var/tmp is open.
    unsigned count = 0;
    if (fs_opendir(&w->d, &FS_SYSTEM, CARD_VAR_TMP) == FS_OK) {
        while (count < UIDS_MAX && fs_readdir(&w->d, &w->st) == FS_OK && w->st.name[0]) {
            long v = w->st.kind == FS_KIND_DIR ? number(w->st.name) : -1;
            if (v >= 0)
                w->uids[count++] = (uint32_t)v;
        }
        fs_closedir(&w->d);
    }
    for (unsigned i = 0; i < count; i++) {
        uint32_t uid = w->uids[i];
        const fs_cred_t *who = &FS_SYSTEM;          // root's (0), or a number that is no user now
        const char *name = NULL;
        for (unsigned k = 0; uid && k < n; k++)
            if (users[k].uid == uid) {
                who = users[k].cred;
                name = users[k].name;
            }
        snprintf(w->path, sizeof(w->path), "%s/%lu", CARD_VAR_TMP, (unsigned long)uid);
        if (!who) {
            say(fn, arg, "owners: %s not swept: %s has no credential record this boot", w->path,
                name);
            continue;
        }
        unsigned removed = stage_sweep_dir(who, w->path, fn, arg);
        if (removed && uid && !name)
            say(fn, arg, "owners: %s, of no user now, emptied of %u file%s", w->path, removed,
                removed == 1 ? "" : "s");
    }
}

// --- the mount and user add -----------------------------------------------------------------

fs_owners_t owners_mount(const uint8_t *ours, const owners_user_t *users, unsigned n,
                         stage_say_fn fn, void *arg) {
    fs_owners_t o = read_owners(ours, &unread);
    fs_set_card_owners(o);
    if (unread != FS_OK) {
        // (Short: say()'s line is 160 bytes.)
        say(fn, arg, "owners: %s can't be read (%.40s): root's alone; 'sd unmount', 'sd mount', "
                     "else 'sd adopt lost'", CARD_OWNERS, fs_strerror(unread));
        return o;
    }
    if (o != FS_OWNERS_OURS) {
        say(fn, arg, "owners: not adopted, for root alone: %s",
            o == FS_OWNERS_NONE ? FS_OWNERS_NONE_WHY : FS_OWNERS_OTHER_WHY);
        return o;
    }
    work_t *w = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*w));
    if (!w) {
        say(fn, arg, "owners: out of memory; the repair and the sweep wait for the next mount");
        return o;
    }
    repair_layout(fn, arg);
    drop_old_state(fn, arg);
    user_dirs(w, 0, "root", fn, arg);
    for (unsigned i = 0; i < n; i++)
        user_dirs(w, users[i].uid, users[i].name, fn, arg);
    sweep(w, users, n, fn, arg);
    heap_release(HEAP_FILES, w);
    return o;
}

fs_err_t owners_user_add(const owners_user_t *u, stage_say_fn fn, void *arg) {
    if (!fs_card_id() || fs_card_owners() != FS_OWNERS_OURS)
        return FS_NOCARD;
    work_t *w = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*w));
    if (!w)
        return FS_NOMEM;
    fs_err_t err = user_dirs(w, u->uid, u->name, fn, arg);
    heap_release(HEAP_FILES, w);
    return err;
}

// --- sd adopt -------------------------------------------------------------------------------

// Directories a step looks at, each: a card with more is refused before the id is written, since
// an entry not looked at would stay another configuration's.
#define ADOPT_ENTRIES_MAX 512

typedef struct {
    fs_dir_t d;
    fs_stat_t ent;                      // the entry read
    char path[8 + 256 + 8];
} adopt_t;

// The entry after `*pos` in `dir` into a->ent, the place after it into *pos: the directory is
// open only while it is read, so what a step does to the entry (an owner changed) is done with
// none open. a->ent.name[0] == 0 at the end. A directory that isn't there is an empty one.
static fs_err_t next_entry(adopt_t *a, const char *dir, uint64_t *pos) {
    fs_err_t err = fs_opendir(&a->d, &FS_SYSTEM, dir);
    if (err != FS_OK) {
        a->ent.name[0] = 0;
        return missing(err) || err == FS_NOTDIR ? FS_OK : err;
    }
    if (*pos)
        err = fs_dir_seek(&a->d, *pos);
    if (err == FS_OK)
        err = fs_readdir(&a->d, &a->ent);
    *pos = fs_dir_tell(&a->d);
    fs_closedir(&a->d);
    // A name with a '/' is no entry of this directory: the layer skips it, and this never acts on
    // one.
    if (err == FS_OK && a->ent.name[0] && strchr(a->ent.name, '/'))
        return FS_INVAL;
    return err;
}

// Whether a user of this configuration has both `name` and `uid`.
static bool user_has(const owners_user_t *users, unsigned n, const char *name, uint32_t uid) {
    for (unsigned i = 0; i < n; i++)
        if (users[i].uid == uid && !strcmp(users[i].name, name))
            return true;
    return false;
}

// Every home: kept for a user with its name and uid, else root's, 0700. Stops on a failure.
static fs_err_t adopt_homes(adopt_t *a, const owners_user_t *users, unsigned n, stage_say_fn fn,
                            void *arg, owners_adopt_report_t *rep) {
    uint64_t pos = 0;
    for (unsigned count = 0;; count++) {
        fs_err_t err = next_entry(a, CARD_HOME, &pos);
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be read: %s", CARD_HOME, fs_strerror(err));
            return err;
        }
        if (!a->ent.name[0])
            return FS_OK;
        if (count >= ADOPT_ENTRIES_MAX) {
            say(fn, arg, "adopt: %s has more than %u entries: the id is not written, so the card "
                         "stays not adopted (what was done so far stays done); root removes or "
                         "hands out some, and runs 'sd adopt' again", CARD_HOME,
                ADOPT_ENTRIES_MAX);
            return FS_NOMEM;
        }
        owners_home(a->ent.name, a->path, sizeof(a->path));
        if (a->ent.kind != FS_KIND_DIR) {
            // Not a home, but the old owner's number would be a user's here: given to root.
            if (a->ent.uid != 0) {
                uint16_t was_uid = a->ent.uid;
                err = fs_set_owner(&FS_SYSTEM, a->path, 0, 0);
                if (err != FS_OK) {
                    say(fn, arg, "adopt: %s can't be given to root: %s", a->path, fs_strerror(err));
                    return err;
                }
                rep->home_files_taken++;
                say(fn, arg, "adopt: %s is not a directory: given to root (was uid %u's)", a->path,
                    (unsigned)was_uid);
            }
            continue;
        }
        if (user_has(users, n, a->ent.name, a->ent.uid)) {
            rep->homes_kept++;
            say(fn, arg, "adopt: %s kept: %s's, uid %u", a->path, a->ent.name,
                (unsigned)a->ent.uid);
            continue;
        }
        uint16_t was = a->ent.uid;
        // The directory itself, root's and 0700. What is inside keeps its numbers.
        err = stage_put_right(&FS_SYSTEM, a->path, FS_MODE_DIR_PRIVATE, 0, NULL);
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be given to root: %s", a->path, fs_strerror(err));
            return err;
        }
        rep->homes_taken++;
        say(fn, arg, "adopt: %s given to root, 0700 (was uid %u's): root's chown -R hands it out, "
                     "rm -r removes it", a->path, (unsigned)was);
    }
}

// A directory's name as a uid: digits, no leading zero, at most 65535. False for any other name.
static bool uid_name(const char *name, uint32_t *uid) {
    long v = number(name);
    if (v < 0 || v > 65535)
        return false;
    *uid = (uint32_t)v;
    return true;
}

// Whether the home of a user of this configuration with `uid` is a directory of that uid's now:
// adopt_homes() kept it. Then, and only then, the uid is the same person as before.
static bool home_kept(adopt_t *a, const owners_user_t *users, unsigned n, uint32_t uid) {
    for (unsigned i = 0; i < n; i++) {
        if (users[i].uid != uid)
            continue;
        char home[8 + 256];
        owners_home(users[i].name, home, sizeof(home));
        return fs_stat(&FS_SYSTEM, home, &a->ent) == FS_OK && a->ent.kind == FS_KIND_DIR &&
               a->ent.uid == uid;
    }
    return false;
}

// Every /var/mail/<uid> goes the way of that uid's home (permissions.md §6): kept if the home was,
// else given to root, 0700 (not walked). What isn't a uid's directory (the old shape's, or a file)
// is given to root if it isn't already, for nothing is reached by it. Stops on a failure.
static fs_err_t adopt_mail(adopt_t *a, const owners_user_t *users, unsigned n, stage_say_fn fn,
                           void *arg, owners_adopt_report_t *rep) {
    uint64_t pos = 0;
    for (unsigned count = 0;; count++) {
        fs_err_t err = next_entry(a, CARD_MAIL, &pos);
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be read: %s", CARD_MAIL, fs_strerror(err));
            return err;
        }
        if (!a->ent.name[0])
            return FS_OK;
        if (count >= ADOPT_ENTRIES_MAX) {
            say(fn, arg, "adopt: %s has more than %u entries: the id is not written, so the card "
                         "stays not adopted; root removes or hands out some, and runs 'sd adopt' "
                         "again", CARD_MAIL, ADOPT_ENTRIES_MAX);
            return FS_NOMEM;
        }
        snprintf(a->path, sizeof(a->path), "%s/%s", CARD_MAIL, a->ent.name);
        uint32_t uid;
        uint16_t was = a->ent.uid;
        if (a->ent.kind != FS_KIND_DIR || !uid_name(a->ent.name, &uid)) {
            if (was != 0) {
                err = fs_set_owner(&FS_SYSTEM, a->path, 0, 0);
                if (err != FS_OK) {
                    say(fn, arg, "adopt: %s can't be given to root: %s", a->path, fs_strerror(err));
                    return err;
                }
                say(fn, arg, "adopt: %s is no user's mail directory: given to root (was uid %u's)",
                    a->path, (unsigned)was);
            }
            continue;
        }
        if (uid != 0 && was == uid && home_kept(a, users, n, uid)) {
            rep->mail_kept++;
            say(fn, arg, "adopt: %s kept: uid %u's", a->path, (unsigned)uid);
            continue;
        }
        if (uid == 0 && was == 0)
            continue;                   // root's own
        // Taken. `a->ent` was reused by home_kept(): the owner was read before it.
        err = stage_put_right(&FS_SYSTEM, a->path, FS_MODE_DIR_PRIVATE, 0, NULL);
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be given to root: %s", a->path, fs_strerror(err));
            return err;
        }
        rep->mail_taken++;
        say(fn, arg, "adopt: %s given to root, 0700 (was uid %u's): chown -R and mv hand it out, "
                     "rm -r removes it", a->path, (unsigned)was);
    }
}

// Everything inside `root` removed as the system, `root` itself kept: a file, a link (never
// followed: it is listed and removed as itself) or a directory, down to the end of a->path, which
// is the cursor. Each pass looks at the first entry of the directory the cursor is in: an empty
// one is removed and the cursor goes up, a directory is entered, anything else removed. Counts
// what it removed in *removed. FS_OK, or the failure (a name past the path buffer: FS_NAMETOOLONG,
// an entry busy or refused).
static fs_err_t empty_tree(adopt_t *a, const char *root, unsigned *removed) {
    size_t base = strlen(root);
    if (base >= sizeof(a->path))
        return FS_NAMETOOLONG;
    memcpy(a->path, root, base + 1);
    for (;;) {
        size_t len = strlen(a->path);
        uint64_t pos = 0;
        fs_err_t err = next_entry(a, a->path, &pos);
        if (err != FS_OK)
            return err;
        if (!a->ent.name[0]) {                  // nothing left in this directory
            if (len == base)
                return FS_OK;
            err = fs_remove(&FS_SYSTEM, a->path);
            if (err != FS_OK)
                return err;
            (*removed)++;
            *strrchr(a->path, '/') = 0;
            continue;
        }
        size_t nl = strlen(a->ent.name);
        if (len + 1 + nl >= sizeof(a->path))
            return FS_NAMETOOLONG;
        a->path[len] = '/';
        memcpy(a->path + len + 1, a->ent.name, nl + 1);
        if (a->ent.kind == FS_KIND_DIR)
            continue;                           // in, and empty it
        err = fs_remove(&FS_SYSTEM, a->path);
        if (err != FS_OK)
            return err;
        (*removed)++;
        a->path[len] = 0;
    }
}

// Every staging directory /var/tmp/<uid> emptied, whatever is in it: files, links and directories,
// as the system (a staging directory holds only files, but a card of another configuration holds
// what it holds, and what survives would be kept as a local user's).
static fs_err_t adopt_staging(adopt_t *a, stage_say_fn fn, void *arg,
                              owners_adopt_report_t *rep) {
    uint64_t pos = 0;
    for (unsigned count = 0;; count++) {
        fs_err_t err = next_entry(a, CARD_VAR_TMP, &pos);
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be read: %s", CARD_VAR_TMP, fs_strerror(err));
            return err;
        }
        if (!a->ent.name[0])
            return FS_OK;
        if (count >= ADOPT_ENTRIES_MAX) {
            say(fn, arg, "adopt: %s has more than %u entries: the id is not written, so the card "
                         "stays not adopted (what was done so far stays done); root removes some "
                         "and runs 'sd adopt' again", CARD_VAR_TMP, ADOPT_ENTRIES_MAX);
            return FS_NOMEM;
        }
        if (a->ent.kind != FS_KIND_DIR || number(a->ent.name) < 0)
            continue;
        char dir[sizeof(a->path)];
        snprintf(dir, sizeof(dir), "%s/%s", CARD_VAR_TMP, a->ent.name);
        unsigned removed = 0;
        err = empty_tree(a, dir, &removed);
        rep->files_removed += removed;
        if (err != FS_OK) {
            say(fn, arg, "adopt: %s can't be emptied (at %s): %s; the id is not written, so the "
                         "card stays not adopted: root removes it and runs 'sd adopt' again", dir,
                a->path, fs_strerror(err));
            return err;
        }
        rep->staging_emptied++;
        if (removed)
            say(fn, arg, "adopt: %s emptied of %u entr%s", dir, removed, removed == 1 ? "y" : "ies");
    }
}

// Every gate put back to its default, root's (groups.md §5.2): a gate names its group by gid, and
// after a configuration reset the same gid may be a new group's. A missing one (or its directory)
// is the mount's to make; one that isn't a file is named and left, closed to all but root.
static fs_err_t adopt_gates(stage_say_fn fn, void *arg, owners_adopt_report_t *rep) {
    size_t n;
    const stage_gate_t *g = stage_gates(&n);
    for (size_t i = 0; i < n; i++) {
        stage_gate_done_t done;
        fs_err_t err = stage_gate_put(&FS_SYSTEM, &g[i], true, &done);
        if (err == FS_OK && done == STAGE_GATE_RESET) {
            rep->gates_reset++;
            say(fn, arg, "adopt: %s reset: root's, %04o", g[i].path, g[i].mode);
        } else if (err == FS_EXIST) {
            say(fn, arg, "adopt: %s is not a regular file: left (%s closed to all but root)",
                g[i].path, g[i].name);
        } else if (err != FS_OK && !missing(err)) {
            say(fn, arg, "adopt: %s can't be reset: %s; the id is not written, so the card stays "
                         "not adopted: root looks at it and runs 'sd adopt' again", g[i].path,
                fs_strerror(err));
            return err;
        }
    }
    return FS_OK;
}

// A change of a package that wasn't finished: the next `pkg` would put its programs and libraries in place, when root has looked
// already. It gets a name that `pkg` doesn't know, and root has it all.
static fs_err_t set_aside(const char *name, stage_say_fn fn, void *arg, owners_adopt_report_t *rep) {
    char from[sizeof CARD_APPS + 16], to[sizeof from + 8];
    fs_err_t err = FS_EXIST;
    snprintf(from, sizeof from, "%s/%s", CARD_APPS, name);
    for (unsigned k = 1; err == FS_EXIST && k < 100; k++) {
        snprintf(to, sizeof to, "%s-%u", from, k);
        err = fs_rename(&FS_SYSTEM, from, to, 0);
    }
    if (missing(err))
        return FS_OK;
    if (err == FS_OK) {
        rep->set_aside++;
        say(fn, arg, "adopt: %s is now %s: 'pkg' doesn't finish it", from, to);
    } else {
        say(fn, arg, "adopt: %s can't be renamed: %s; the id is not written, so the card stays not adopted: root looks at it and "
                     "runs 'sd adopt' again", from, fs_strerror(err));
    }
    return err;
}

// Closed to all but root if anything is in it. The mount leaves it so (repair_layout()).
static fs_err_t close_dir(adopt_t *a, const char *dir, stage_say_fn fn, void *arg, bool *closed) {
    uint64_t pos = 0;
    fs_err_t err = next_entry(a, dir, &pos);
    if (err == FS_OK && !a->ent.name[0])
        return FS_OK;
    if (err == FS_OK || err == FS_INVAL)        // a name that is none is something in it, too
        err = stage_put_right(&FS_SYSTEM, dir, FS_MODE_DIR_PRIVATE, 0, NULL);
    if (err != FS_OK) {
        say(fn, arg, "adopt: %s can't be closed: %s; the id is not written, so the card stays not adopted: "
                     "root looks at it and runs 'sd adopt' again", dir, fs_strerror(err));
        return err;
    }
    *closed = true;
    say(fn, arg, "adopt: %s closed to all but root, 0700", dir);
    return FS_OK;
}

// Everybody may start what root installed in /var/bin, with the libraries in /var/lib (files/maystart.h), and the card's root was
// another one: closed until root has looked.
static fs_err_t adopt_programs(adopt_t *a, stage_say_fn fn, void *arg, owners_adopt_report_t *rep) {
    fs_err_t err = set_aside(".ready", fn, arg, rep);
    if (err == FS_OK)
        err = set_aside(".old", fn, arg, rep);
    if (err == FS_OK)
        err = close_dir(a, CARD_BIN, fn, arg, &rep->programs_closed);
    return err == FS_OK ? close_dir(a, CARD_LIB, fn, arg, &rep->libraries_closed) : err;
}

// The boot script: not marked to run any more, as root's entries are switched off. It runs as root with nobody there,
// and a card written elsewhere can have it as root's. What isn't a file never starts.
static fs_err_t adopt_boot(stage_say_fn fn, void *arg, owners_adopt_report_t *rep) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_SYSTEM, CARD_AUTORUN, &st);
    if (missing(err) || err == FS_NOTDIR || (err == FS_OK && (st.kind != FS_KIND_FILE || !(st.mode & 0111))))
        return FS_OK;
    if (err == FS_OK)
        err = fs_set_mode(&FS_SYSTEM, CARD_AUTORUN, st.mode & 07777 & ~0111u);
    if (err != FS_OK) {
        say(fn, arg, "adopt: %s can't be switched off: %s; the id is not written, so the card stays not adopted: "
                     "root looks at it and runs 'sd adopt' again", CARD_AUTORUN, fs_strerror(err));
        return err;
    }
    rep->boot_off = true;
    say(fn, arg, "adopt: %s switched off: root looks before 'chmod +x'", CARD_AUTORUN);
    return FS_OK;
}

// The top-level entries that aren't root's: named, and left. Root hands them out or removes them.
static void adopt_loose(adopt_t *a, stage_say_fn fn, void *arg, owners_adopt_report_t *rep) {
    uint64_t pos = 0;
    for (unsigned count = 0; count < ADOPT_ENTRIES_MAX; count++) {
        if (next_entry(a, "/", &pos) != FS_OK || !a->ent.name[0])
            return;
        if (a->ent.uid != 0) {
            rep->loose++;
            say(fn, arg, "adopt: /%s is uid %u's, left: root's chown or rm", a->ent.name,
                (unsigned)a->ent.uid);
        }
    }
}

// Why `sd adopt` (or, with `lost`, `sd adopt lost`) takes no card as this one is now, said, and
// which result that is; OWNERS_ADOPT_DONE: it may go on. What the mount found may not be so any
// more, so the file is read again: without `lost` a card is taken only when it reads as another
// configuration's, with `lost` only when the mount found a file and it is now gone or can't be
// read.
static owners_adopt_result_t adopt_refusal(const fs_cred_t *who, const uint8_t *ours, bool lost,
                                           stage_say_fn fn, void *arg) {
    if (!fs_cred_is_root(who)) {
        say(fn, arg, "adopt: root's alone");
        return OWNERS_ADOPT_NOT_ROOT;
    }
    switch (fs_card_owners()) {
    case FS_OWNERS_OURS:
        say(fn, arg, "adopt: the card is this configuration's already");
        return OWNERS_ADOPT_ALREADY;
    case FS_OWNERS_NONE:
        // No id at all: "root's" says nothing about who wrote a file here (§6), so nothing is
        // kept by marking it.
        say(fn, arg, "adopt: %s; 'sd adopt' is for a card of another configuration", FS_OWNERS_NONE_WHY);
        return OWNERS_ADOPT_NO_FILE;
    case FS_OWNERS_OTHER:
        break;
    default:
        say(fn, arg, "adopt: no card is mounted");
        return OWNERS_ADOPT_FAILED;
    }
    if (!ours) {
        say(fn, arg, "adopt: this board has no configuration id (owner secret) to write");
        return OWNERS_ADOPT_FAILED;
    }
    fs_err_t unreadable;
    fs_owners_t now = read_owners(ours, &unreadable);
    // No memory says nothing about the file.
    if (unreadable == FS_NOMEM) {
        say(fn, arg, "adopt: out of memory; nothing was changed");
        return OWNERS_ADOPT_FAILED;
    }
    if (unreadable == FS_OK && now == FS_OWNERS_OURS) {
        say(fn, arg, "adopt: the card is this configuration's: 'sd unmount', 'sd mount'");
        return OWNERS_ADOPT_ALREADY;
    }
    // The mount couldn't read it, and now there is none: whether the card ever had one isn't
    // known until a mount has looked.
    if (unread != FS_OK && unreadable == FS_OK && now == FS_OWNERS_NONE) {
        say(fn, arg, "adopt: nothing was changed: 'sd unmount', 'sd mount' and look again");
        return OWNERS_ADOPT_FAILED;
    }
    if (lost) {
        if (unreadable != FS_OK || now == FS_OWNERS_NONE)
            return OWNERS_ADOPT_DONE;
        say(fn, arg, "adopt: %s can be read: nothing was changed; 'sd adopt' takes this card",
            CARD_OWNERS);
        return OWNERS_ADOPT_FAILED;
    }
    if (unreadable != FS_OK) {
        say(fn, arg, "adopt: %s can't be read (%s): nothing was changed", CARD_OWNERS,
            fs_strerror(unreadable));
        say(fn, arg, "adopt: 'sd unmount', 'sd mount' and look again; if it stays so, 'sd adopt "
                     "lost' takes the card without it");
        return OWNERS_ADOPT_FAILED;
    }
    if (now == FS_OWNERS_NONE) {
        say(fn, arg, "adopt: %s is gone since the mount: nothing was changed; 'sd adopt lost' takes "
                     "the card without it", CARD_OWNERS);
        return OWNERS_ADOPT_NO_FILE;
    }
    return OWNERS_ADOPT_DONE;
}

// What `sd adopt lost` shows before it asks: the homes and the top of the card, with whose each
// entry is.
static void show_dir(adopt_t *a, const char *dir, stage_say_fn fn, void *arg) {
    uint64_t pos = 0;
    fs_err_t err;
    unsigned n = 0;
    while ((err = next_entry(a, dir, &pos)) == FS_OK && a->ent.name[0]) {
        if (n++ == ADOPT_ENTRIES_MAX) {
            say(fn, arg, "adopt: %s has more entries: not all shown", dir);
            return;
        }
        // The owner first: a long name is cut at say()'s line.
        say(fn, arg, "adopt: uid %u's %s%s%s%s", (unsigned)a->ent.uid, dir, dir[1] ? "/" : "",
            a->ent.name, a->ent.kind == FS_KIND_DIR ? "/" : "");
    }
    if (err != FS_OK)
        say(fn, arg, "adopt: %s can't be read: %s", dir, fs_strerror(err));
}

owners_adopt_result_t owners_adopt_lost_show(const fs_cred_t *who, const uint8_t *ours,
                                             stage_say_fn fn, void *arg) {
    owners_adopt_result_t r = adopt_refusal(who, ours, true, fn, arg);
    if (r != OWNERS_ADOPT_DONE)
        return r;
    adopt_t *a = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*a));
    if (!a) {
        say(fn, arg, "adopt: out of memory; nothing was changed");
        return OWNERS_ADOPT_FAILED;
    }
    say(fn, arg, "adopt: nothing says whose this card is. On it:");
    show_dir(a, "/", fn, arg);
    show_dir(a, CARD_HOME, fn, arg);
    heap_release(HEAP_FILES, a);
    return r;
}

static owners_adopt_result_t adopt(const fs_cred_t *who, const uint8_t *ours, bool lost,
                                   const owners_user_t *users, unsigned n,
                                   owners_cron_off_fn cron_off, stage_say_fn fn, void *arg,
                                   owners_adopt_report_t *rep) {
    owners_adopt_report_t none;
    if (!rep)
        rep = &none;
    *rep = (owners_adopt_report_t){ 0 };
    owners_adopt_result_t refused = adopt_refusal(who, ours, lost, fn, arg);
    if (refused != OWNERS_ADOPT_DONE)
        return refused;
    adopt_t *a = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*a));
    if (!a) {
        say(fn, arg, "adopt: out of memory; nothing was changed");
        return OWNERS_ADOPT_FAILED;
    }
    owners_adopt_result_t result = OWNERS_ADOPT_FAILED;
    fs_err_t err = adopt_homes(a, users, n, fn, arg, rep);
    if (err == FS_OK)
        err = adopt_mail(a, users, n, fn, arg, rep);
    if (err == FS_OK && cron_off) {
        // Root's are switched off, since they now run as root; those that aren't root's are
        // removed: their uids are the old configuration's (§6, §8.1).
        const char *why = cron_off(&rep->entries_off, &rep->entries_removed);
        if (why) {
            say(fn, arg, "adopt: the scheduled entries can't be switched off: %s", why);
            err = FS_IO;
        } else {
            if (rep->entries_off)
                say(fn, arg, "adopt: %u scheduled entr%s switched off: root looks before 'cron "
                             "enable'", rep->entries_off, rep->entries_off == 1 ? "y" : "ies");
            if (rep->entries_removed)
                say(fn, arg, "adopt: %u scheduled entr%s of users removed",
                    rep->entries_removed, rep->entries_removed == 1 ? "y" : "ies");
        }
    }
    if (err == FS_OK)
        err = adopt_boot(fn, arg, rep);
    if (err == FS_OK)
        err = adopt_gates(fn, arg, rep);
    if (err == FS_OK)
        err = adopt_programs(a, fn, arg, rep);
    if (err == FS_OK)
        err = adopt_staging(a, fn, arg, rep);
    if (err == FS_OK) {
        adopt_loose(a, fn, arg, rep);
        // The id last: until it is there, nothing of this is final, and a card that stopped
        // half way is still not adopted.
        err = owners_write(ours);
        if (err != FS_OK)
            say(fn, arg, "adopt: %s can't be written: %s; the card stays not adopted", CARD_OWNERS,
                fs_strerror(err));
    }
    heap_release(HEAP_FILES, a);
    if (err != FS_OK)
        return result;
    // As a mount does it: the id read, the layer told, the repair, the users' homes and the sweep.
    if (owners_mount(ours, users, n, fn, arg) != FS_OWNERS_OURS) {
        say(fn, arg, "adopt: the id was written but the card did not read as this configuration's "
                     "afterwards: a remount ('sd unmount', 'sd mount') finishes the job");
        return result;
    }
    say(fn, arg, "adopt: mail directories: %u kept, %u given to root; %u gate%s reset",
        rep->mail_kept, rep->mail_taken, rep->gates_reset, rep->gates_reset == 1 ? "" : "s");
    say(fn, arg, "adopt: done: %u home%s kept, %u given to root (and %u other entr%s of %s), %u "
                 "scheduled entr%s off, %u staging director%s emptied, %u top-level entr%s not "
                 "root's",
        rep->homes_kept, rep->homes_kept == 1 ? "" : "s", rep->homes_taken, rep->home_files_taken,
        rep->home_files_taken == 1 ? "y" : "ies", CARD_HOME, rep->entries_off,
        rep->entries_off == 1 ? "y" : "ies", rep->staging_emptied,
        rep->staging_emptied == 1 ? "y" : "ies", rep->loose, rep->loose == 1 ? "y" : "ies");
    return OWNERS_ADOPT_DONE;
}

owners_adopt_result_t owners_adopt(const fs_cred_t *who, const uint8_t *ours,
                                   const owners_user_t *users, unsigned n,
                                   owners_cron_off_fn cron_off, stage_say_fn fn, void *arg,
                                   owners_adopt_report_t *rep) {
    return adopt(who, ours, false, users, n, cron_off, fn, arg, rep);
}

owners_adopt_result_t owners_adopt_lost(const fs_cred_t *who, const uint8_t *ours,
                                        const owners_user_t *users, unsigned n,
                                        owners_cron_off_fn cron_off, stage_say_fn fn, void *arg,
                                        owners_adopt_report_t *rep) {
    return adopt(who, ours, true, users, n, cron_off, fn, arg, rep);
}
