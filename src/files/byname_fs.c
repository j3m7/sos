// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script or a program by its name, the card's side (docs/design/run-by-name.md): shell_byname()
// (shell/shell.h) over the file layer. The search and the first line are shell/byname.c's; here
// are the questions it asks of the card, each as the shell's user (files_cred()), so a directory
// or file the user may not reach is passed over or refused with the layer's own reason.

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/asdir.h"
#include "files/files.h"
#include "files/maystart.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "shell/byname.h"
#include "shell/shell.h"
#include "shell/tabfile.h"

typedef struct {
    shell_t *sh;
    const fs_cred_t *who;
    char why[80];                   // the gate's reason when it isn't a fixed text
} lookup_t;

// The fs_stat_t (296 bytes) is this frame's alone.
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
    if (!path_resolve(l->sh->cwd, word, path, size))
        return false;
    if (asdir_dots(l->who, l->sh->cwd, word) != FS_OK)
        path[0] = '\0';                     // "nosuch/../x" names no file
    return true;
}

// The regular files of `dir` that a name can be looked up by and that start with `prefix`
// (byname_card_t.list). The directory is read to its end or BYNAME_SCAN_MAX entries, and closed
// before anything else is asked of the card: the caller opens each name it keeps. The fs_stat_t
// (296 bytes) and the directory handle are this frame's alone.
static __attribute__((noinline)) size_t list(void *ctx, const char *dir, const char *prefix,
                                             size_t plen, char (*names)[BYNAME_NAME_MAX + 1],
                                             size_t max, bool *more) {
    const lookup_t *l = ctx;
    fs_dir_t d;
    if (fs_opendir(&d, l->who, dir) != FS_OK)
        return 0;
    fs_stat_t st;
    size_t n = 0;
    for (unsigned seen = 0;; seen++) {
        fs_err_t err = fs_readdir_name(&d, &st);
        if (err != FS_OK) {                     // a read that failed midway: there may be more
            *more = true;
            break;
        }
        if (!st.name[0])
            break;
        if (seen == BYNAME_SCAN_MAX) {
            *more = true;
            break;
        }
        if (st.kind != FS_KIND_FILE || strncmp(st.name, prefix, plen) || !byname_name_ok(st.name))
            continue;
        if (n == max) {
            *more = true;
            break;
        }
        memcpy(names[n], st.name, strlen(st.name) + 1);       // a name: BYNAME_NAME_MAX bytes at most
        n++;
    }
    fs_closedir(&d);
    return n;
}

// Does this firmware have what runs a `kind`?
static bool in_build(byname_kind_t kind) {
    return kind == BYNAME_LUA ? false : kind == BYNAME_NATIVE ? SOS_HAVE_NATIVE : true;
}

// May the file run as `kind` says: read and execute for the credential the run tests (may_run() in
// script_fs.c; start() in native/run_host.c). The caller's. A small handle, in SRAM as head()'s.
static bool may_exec(void *ctx, const char *path, byname_kind_t kind) {
    const lookup_t *l = ctx;
    if (!in_build(kind))
        return kind == BYNAME_NATIVE;       // gate() says that of a native program, whatever its mark
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f)
        return false;
    bool ok = fs_open(f, l->who, path, FS_O_READ | FS_O_EXEC) == FS_OK;
    if (ok)
        fs_close(f);
    heap_release(HEAP_FILES, f);
    return ok;
}

// files/maystart.h's answer for a start by name. `path` NULL, or a file that can't be opened to run: the gate's alone.
static bool native_may(const lookup_t *l, const char *path, fs_err_t *err) {
#if SOS_HAVE_NATIVE
    fs_file_t *f = path ? heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f)) : NULL;
    bool open = f && fs_open(f, l->who, path, FS_O_READ | FS_O_EXEC) == FS_OK;
    bool ok = native_may_start(l->who, true, open ? f : NULL, path, err);
    if (open)
        fs_close(f);
    heap_release(HEAP_FILES, f);
    return ok;
#else
    (void)l, (void)path, (void)err;
    return false;                               // not asked: gate() has said so
#endif
}

// The gate of what runs a `kind` (docs/design/groups.md §5), as a start tests it (start_refusal() in native/run_host.c): the caller's credential is the starter's, a shell with no channel
// being nobody. NULL if it may be started, else why, for `which`'s "not allowed: ...".
static const char *gate(void *ctx, byname_kind_t kind, const char *path) {
    lookup_t *l = ctx;
    if (kind == BYNAME_NATIVE && !SOS_HAVE_NATIVE)
        return "not in this firmware";
    if (kind == BYNAME_LUA)
        return NO_LUA;
    const char *name = byname_runner(kind);
    const stage_gate_t *g = stage_gate_find(name);
    fs_err_t err = FS_OK;
    if (!g || (kind == BYNAME_NATIVE ? native_may(l, path, &err) : stage_gate_allows(l->who, g, &err)))
        return NULL;
    if (err == FS_OK)
        snprintf(l->why, sizeof(l->why), "ls -l %s", g->path);
    else if (err == FS_EXIST)
        snprintf(l->why, sizeof(l->why), "%s is not a regular file", g->path);
    else if (err == FS_NOCARD)
        snprintf(l->why, sizeof(l->why), "no adopted card to read %s from", g->path);
    else
        snprintf(l->why, sizeof(l->why), "can't read %s (%s)", g->path, fs_strerror(err));
    return l->why;
}

// Is /home/<name> a directory of the shell's user, as `cd` with no argument asks (files_home_dir())?
// A home left to someone else (a user removed and added again has a new uid, permissions.md §5)
// is root's to settle, and its `bin` is not searched. The fs_stat_t (296 bytes) is this frame's alone.
static __attribute__((noinline)) bool home_is_theirs(const fs_cred_t *who, uint16_t uid,
                                                     const char *name) {
    char home[BYNAME_PATH_MAX];
    int n = snprintf(home, sizeof(home), BYNAME_HOME_DIR "/%s", name);
    if (n < 0 || (size_t)n >= sizeof(home))
        return false;
    fs_stat_t st;
    return fs_stat(who, home, &st) == FS_OK && st.kind == FS_KIND_DIR && st.uid == uid;
}

// The user whose `bin` comes first: root's shell and one with no user have none, nor does a user
// whose home isn't theirs.
static const char *search_user(const lookup_t *l) {
    const shell_t *sh = l->sh;
    if (!shell_user_is_root(shell_uid(sh)) && shell_uid(sh) != SHELL_UID_NOBODY && shell_user(sh)[0] &&
        home_is_theirs(l->who, shell_uid(sh), shell_user(sh)))
        return shell_user(sh);
    return NULL;
}

static const byname_card_t card = {is_file, head, resolve, list, may_exec, gate};

// Nothing to look in: no card mounted now, or one that isn't adopted (permissions.md §6), where
// root's credential would still get through. Never mounts one: a mistyped word must not start
// the driver or the mount (its repair and sweep); `sd mount` and the card's own detection do that.
static bool no_card(void) {
    return !sdcard_mounted() || fs_card_not_adopted();
}

byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords, char *path, size_t psize,
                           script_opts_t *opts, char *msg, size_t msize) {
    if (!sh || !word || (!strchr(word, '/') && !byname_name_ok(word)))
        return BYNAME_NOT;                      // not a name: the card isn't looked at
    if (no_card())
        return BYNAME_NOT;
    lookup_t l = {.sh = sh, .who = files_cred(sh)};
    return byname_find(word, search_user(&l), nwords, &card, &l, path, psize, opts, msg,
                       msize);
}

bool files_byname_installed(const fs_cred_t *who, uint16_t uid, const char *user, const char *name) {
    if (!SOS_HAVE_NATIVE || !byname_name_ok(name) || no_card())
        return false;
    // Not on the stack: `cron add`, which asks, has its own line and words there.
    struct { char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX]; } *t = fs_files_alloc(HEAP_FILES, sizeof(*t));
    if (!t)
        return false;
    lookup_t l = {.who = who};                  // no shell: a name needs no working directory
    const char *own = uid && home_is_theirs(who, uid, user) ? user : NULL;
    bool installed = byname_find(name, own, 0, &card, &l, t->path, sizeof(t->path), NULL, t->msg, sizeof(t->msg)) == BYNAME_NATIVE &&
                     byname_is_system_path(t->path);
    heap_release(HEAP_FILES, t);
    return installed;
}

// `which` (shell_core.c's weak default says "not found" for builds without the card's side).
// Its own frame: the lookup's path and first line.
__attribute__((noinline)) bool shell_byname_which(shell_t *sh, const char *word, char *out,
                                                  size_t size) {
    if (!sh || !word || !out || !size)
        return false;
    if (no_card() || (!strchr(word, '/') && !byname_name_ok(word))) {
        snprintf(out, size, "not found");
        return false;
    }
    lookup_t l = {.sh = sh, .who = files_cred(sh)};
    return byname_which(word, search_user(&l), &card, &l, out, size);
}

// The file beside the program at `path` (shell/tabfile.h), read as the caller, for `use`. The path becomes the file's.
static void with_tabfile(lookup_t *l, char *path, unsigned uid, shell_tab_fn use, void *arg) {
    char *text = tabfile_path(path) ? fs_files_alloc(HEAP_FILES, TABFILE_MAX + 1) : NULL;
    const char *why;
    const int n = text ? head(l, path, text, TABFILE_MAX + 1, &why) : -1;
    const bool fits = n >= 0 && n <= TABFILE_MAX;
    use(fits ? text : NULL, fits ? (size_t)n : 0, uid, arg);
    heap_release(HEAP_FILES, text);
}

// Is `word` a program the caller's shell would run by that name: Tab then completes what its file says, or file
// names. The path is in the scratch block, not on the stack: Tab is in the console's input path.
__attribute__((noinline)) bool shell_byname_app(shell_t *sh, const char *word, bool root, shell_tab_fn use, void *arg) {
    if (!sh || !word || no_card() || (!strchr(word, '/') && !byname_name_ok(word)))
        return false;
    byname_scratch_t *s = fs_files_alloc(HEAP_FILES, sizeof(*s));
    if (!s)
        return false;
    char msg[1];
    lookup_t l = {.sh = sh, .who = files_cred(sh)};
    const unsigned uid = root ? SHELL_UID_ROOT : shell_uid(sh);
    bool app = byname_is_app(byname_find(word, root ? NULL : search_user(&l), 1, &card, &l, s->path, sizeof(s->path), NULL,
                           msg, sizeof(msg)));
    if (app && strchr(word, '/'))           // a path may be anybody's program: nothing is read beside it
        use(NULL, 0, uid, arg);
    else if (app)
        with_tabfile(&l, s->path, uid, use, arg);
    heap_release(HEAP_FILES, s);
    return app;
}

// The names the caller may run that start with `prefix` (Tab, `help`): byname_names() over the
// card. The block of names and a path is the heap's.
__attribute__((noinline)) size_t shell_byname_names(shell_t *sh, const char *prefix, size_t limit,
                                                    byname_name_fn fn, void *arg, bool *more) {
    if (more)
        *more = false;
    if (!sh || no_card())
        return 0;
    byname_scratch_t *s = fs_files_alloc(HEAP_FILES, sizeof(*s));
    if (!s)
        return 0;
    lookup_t l = {.sh = sh, .who = files_cred(sh)};
    size_t n = byname_names(prefix, limit, search_user(&l), &card, &l, s, fn, arg, more);
    heap_release(HEAP_FILES, s);
    return n;
}

// --- `which` and `help`'s list of apps (docs/design/run-by-name.md §8) ------------------------

// One word of `which`: a built-in, or what the lookup says. `out` is BYNAME_WHICH_MAX bytes, the
// heap's (a path and its verdict don't fit the stack of a command).
static __attribute__((noinline)) bool which_one(shell_t *sh, const char *word, char *out) {
    if (shell_is_builtin(word)) {
        shell_printf(sh, "%s: built-in\n", word);
        return true;
    }
    bool found = shell_byname_which(sh, word, out, BYNAME_WHICH_MAX);
    shell_printf(sh, "%s: %s\n", word, out);
    return found;
}

void shell_which(shell_t *sh, int argc, char **argv) {
    if (argc < 2 || argc > SHELL_WORDS_MAX) {      // each is looked for on the card, in one go
        shell_eprintf(sh, argc < 2 ? "usage: which <name>...\n" : "which: at most 31 names\n");
        shell_job_misused(sh);
        return;
    }
    char *out = fs_files_alloc(HEAP_FILES, BYNAME_WHICH_MAX);
    if (!out) {
        shell_eprintf(sh, "which: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    bool missing = false;
    for (int i = 1; i < argc; i++)
        if (!which_one(sh, argv[i], out))
            missing = true;
    heap_release(HEAP_FILES, out);
    if (missing)
        shell_job_failed_whole(sh);
}

#define APPS_ROWS (2 * BYNAME_TAB_MAX)  // the user's bin and /var/bin: each gives that many at most
#define APPS_WIDTH 76                   // columns of a row of names, its indent counted

typedef struct {
    char name[APPS_ROWS][BYNAME_NAME_MAX + 1];
    size_t n;
    shell_t *sh;
} apps_t;

static void take_app(const char *name, byname_kind_t kind, void *arg) {
    apps_t *a = arg;
    (void)kind;
    if (a->n < APPS_ROWS && !shell_is_builtin(name))        // a built-in of that name hides it
        snprintf(a->name[a->n++], sizeof(a->name[0]), "%s", name);
}

void shell_apps_help(shell_t *sh) {
    // 4.2 KB, the heap's, as for Tab
    apps_t *a = fs_files_alloc(HEAP_FILES, sizeof(*a));
    if (!a)
        return;
    a->n = 0;
    bool more = false;
    shell_byname_names(sh, "", 0, take_app, a, &more);
    if (a->n) {
        for (size_t i = 1; i < a->n; i++) {         // by name; the two bins are two sorted runs
            char tmp[BYNAME_NAME_MAX + 1];
            memcpy(tmp, a->name[i], sizeof(tmp));
            size_t j = i;
            for (; j > 0 && strcmp(a->name[j - 1], tmp) > 0; j--)
                memcpy(a->name[j], a->name[j - 1], sizeof(tmp));
            memcpy(a->name[j], tmp, sizeof(tmp));
        }
        shell_printf(sh, "apps:\n");
        size_t col = 0;
        for (size_t i = 0; i <= a->n; i++) {
            const char *w = i < a->n ? a->name[i] : more ? "..." : NULL;
            if (!w)
                break;
            size_t len = strlen(w);
            if (col && col + 2 + len > APPS_WIDTH) {
                shell_printf(sh, "\n");
                col = 0;
            }
            shell_printf(sh, "  %s", w);
            col += 2 + len;
        }
        shell_printf(sh, "\n");
    }
    heap_release(HEAP_FILES, a);
}
