// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm [-r] [-f] [-v] <path>...: delete files or empty directories; with -r whole trees (#675). One
// shell job over the paths (copied: globbing.md §4.6), a few a step, and over each tree with the
// tree walker (walk.h): a bounded amount of work per main-loop pass, so a tree of thousands of
// files, or a line of 256 names (globbing, #987), keeps SSH, the console and the watchdog going,
// and Ctrl-C stops it between entries. The paths not reached then stay.
//
// Each path in turn, as POSIX rm does: one that is refused or fails (a match another session
// deleted first: "no such file") is reported, the rest still go, and the command fails.
//
// Refusals, checked for each path before anything of it is deleted: "/", the shell's working
// directory, the caller's home (and, with sudo, root's), and anything above them. What a caller may
// delete is the file layer's test of owner and mode at each call (permissions.md §4): /sys, /var itself and /var/conf are root's, and a
// directory is emptied entry by entry, each tested on its way out.
//
// An entry that can't go (open by another command: FS_BUSY; read-only; a path over 511 bytes; a
// directory 128 levels below the tree's top, walk.h) is
// reported with its path and the reason, the rest is still deleted, the directories above it
// stay (not empty), and the command fails with the count left. One log line per `rm -r`, not
// one per file. Every lookup, open and delete goes through the file layer as the shell
// (files_cred()), the results worded by fs_strerror().
//
// The layer doesn't lock an open directory against removal (walk.h), so `rm -r` also refuses a
// tree holding another shell's working directory, and one overlapping another `rm -r`'s. Other
// readers of a directory in the tree (ls, `tar c`, SFTP) may see it go from under them (their
// handle says FS_STALE).

#include "files/asdir.h"
#include "files/rm.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/path.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "fs/fs.h"
#if SOS_HAVE_LUA
#include "script/script_host.h"
#endif
#include "shell/options.h"
#include "shell/script.h"

#define PATH_LEN  256           // a typed path, resolved: up to 255 bytes, and its NUL. The walk
                                // below it reaches further (WALK_PATH_LEN, #1427).
#define STEP_US   20000         // work per job step before letting the main loop run
#define STEP_MAX  64            // and at most this many walk steps
#define LINE_MAX  (WALK_PATH_LEN + 256 + 64)    // one entry's line at most: a walked directory,
                                                // a name (255 bytes), why
_Static_assert(LINE_MAX <= SHELL_ROOM_MAX, "an output offers that much when it is empty");
#define USAGE     "rm [-rfv] <path>..."
#define RMDIR_USAGE "rmdir [-v] <dir>..."
#define RM_STEP   8             // paths started in one step at most

// A line of pieces (NULL-terminated), control characters shown as '?': shell_printf() cuts its lines at 256
// bytes, and a path and a name can be longer together than that.
static void say(shell_t *sh, bool err, ...) {
    va_list ap;
    va_start(ap, err);
    for (const char *p; (p = va_arg(ap, const char *));)
        files_put_name(sh, err, p);
    va_end(ap);
    (err ? shell_ewrite : shell_write)(sh, "\n", 1);
}

// --- rm -r: the job ----------------------------------------------------------------------------

typedef struct {
    walk_t walk;
    char top[PATH_LEN];         // the tree, resolved: for the log, and other rm -r's
    char arg[PATH_LEN];         // the path as typed, for the summary
    bool verbose;
    bool kept[WALK_LEVELS];     // per level being walked: something in it stays
    unsigned files, dirs, left;
} rmr_job_t;

// The command's job: the paths, and the tree being deleted (-r), if any.
typedef struct {
    char **names;               // as typed, copied (files_copy_names())
    int n, next;
    bool recursive, verbose;
    bool only_dirs;             // it is rmdir
    bool force;                 // -f: a path that isn't there is no failure
    rmr_job_t *tree;            // NULL between paths
    char dir[SHELL_PATH_MAX];   // the working directory it started in: names resolve against
                                // it, never the shell's current one (jobs.md §3)
    files_hold_t hold;          // the files hold (files.h), given back at the end
} rm_job_t;

// The rm -r jobs running, one per shell at most: two on overlapping trees would delete
// directories the other has open (walk.h: the layer doesn't lock an open directory).
// As many rm -r jobs as can run at once: a foreground one in each shell, the background ones the
// board allows, and cron's task (#784: 8 slots turned the 9th away as "out of memory").
#define RM_RUNNING_MAX (SHELL_MAX_SHELLS + SOS_JOBS_BG_MAX + 1)
static rmr_job_t *running[RM_RUNNING_MAX];

static void plural(char *buf, size_t n, unsigned count, const char *one, const char *many) {
    snprintf(buf, n, "%u %s", count, count == 1 ? one : many);
}

// "1 directory, 12 files deleted" (", 2 left").
static void counts(const rmr_job_t *j, char *buf, size_t n) {
    char d[32], f[32];
    plural(d, sizeof(d), j->dirs, "directory", "directories");
    plural(f, sizeof(f), j->files, "file", "files");
    int len = snprintf(buf, n, "%s, %s deleted", d, f);
    if (j->left && len > 0 && (size_t)len < n)
        snprintf(buf + len, n - (size_t)len, ", %u left", j->left);
}

// The tree is done (or `stopped`, why): its summary and log line, then it's freed.
static void tree_end(shell_t *sh, rmr_job_t *j, const char *stopped) {
    walk_stop(&j->walk);
    for (int i = 0; i < RM_RUNNING_MAX; i++)
        if (running[i] == j)
            running[i] = NULL;
    char c[96];
    counts(j, c, sizeof(c));
    if (stopped)
        say(sh, true, "rm: ", j->arg, ": stopped (", stopped, "): ", c, NULL);
    else
        say(sh, false, "rm: ", j->arg, ": ", c, NULL);
    if (stopped || j->left)
        shell_job_failed(sh);
    // The counts first: a log line is cut at LOG_LINE_MAX.
    log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "rm -r: %s%s%s: %s (from %s)", c,
            stopped ? ", stopped: " : "", stopped ? stopped : "", j->top,
            sh->io ? sh->io->name : "?");
    heap_release(HEAP_FILES, j);
}

// Something in level `depth` - 1 (the directory being walked) stays: it, and so every directory
// above it, can't be deleted.
static void keep_parent(rmr_job_t *j) {
    int d = walk_depth(&j->walk);
    if (d > 0)
        j->kept[d - 1] = true;
}

static void left(shell_t *sh, rmr_job_t *j, const char *path, const char *name, const char *why) {
    say(sh, true, "rm: ", path, name ? "/" : "", name ? name : "", ": ", why, NULL);
    j->left++;
    keep_parent(j);
}

// Delete the walk's current entry (a file, or a directory just left), as the shell
// (files_cred()), the result worded by fs_strerror().
static void delete_entry(shell_t *sh, rmr_job_t *j, bool dir) {
    const char *path = walk_path(&j->walk);
    files_note_change(sh, path);
    fs_err_t err = fs_remove(files_cred(sh), path);
    if (err != FS_OK) {
        left(sh, j, path, NULL, fs_strerror(err));
        return;
    }
    walk_removed(&j->walk);
    if (dir)
        j->dirs++;
    else
        j->files++;
    if (j->verbose)
        say(sh, false, "deleted ", path, dir ? "/" : "", NULL);
}

// Some of the tree's work: false once it has ended (tree_end()), true for more (or to wait for
// the client to read).
static bool tree_step(shell_t *sh, rmr_job_t *j) {
    uint64_t t0 = time_us_64();
    for (int n = 0; n < STEP_MAX && loop_step_more(t0, time_us_64(), STEP_US, (unsigned)n); n++) {
        if (!shell_job_room(sh, LINE_MAX))
            return true;                    // wait for the client to read
        fs_stat_t st;
        int err;
        walk_event_t e = walk_next(&j->walk, &st, &err);
        switch (e) {
        case WALK_FILE:
            delete_entry(sh, j, false);
            break;
        case WALK_ENTER:
            j->kept[walk_depth(&j->walk) - 1] = false;
            break;
        case WALK_LEAVE: {
            int d = walk_depth(&j->walk);   // the level just left was d
            if (j->kept[d]) {
                j->left++;                  // said already, for what's in it
                keep_parent(j);
            } else {
                delete_entry(sh, j, true);
            }
            break;
        }
        case WALK_ERROR:
            // Too long: the name after its directory. Too deep: the directory not entered,
            // which stays with what is in it.
            left(sh, j, walk_path(&j->walk), err == WALK_TOO_LONG ? st.name : NULL,
                 walk_strerror(err));
            break;
        case WALK_MORE:
            break;
        case WALK_END:
            tree_end(sh, j, NULL);
            return false;
        }
    }
    shell_job_ready(sh);                    // the walk goes on: no sleep (#1079)
    return true;
}

// --- the command ---------------------------------------------------------------------------------

// Is `path` the home of that user, or above it? By its name alone, whoever has it now: a lookup
// that failed (files_home_dir()) must not let it go.
static __attribute__((noinline)) bool is_home(shell_t *sh, const char *path, uint16_t uid,
                                              const char *name) {
    char home[SHELL_PATH_MAX];
    if (shell_user_is_root(uid))
        snprintf(home, sizeof(home), "%s", CARD_ROOT_HOME);
    else if (uid == SHELL_UID_NOBODY || !name[0])
        return false;
    else
        snprintf(home, sizeof(home), "%s/%s", CARD_HOME, name);
    return rm_cwd_within(files_cred(sh), path, home);
}

// Why `path` (resolved; `dir`: a directory; `in_cwd`: samepath_move(path, sh->cwd)) may not
// be deleted, or NULL. Checked before anything of it is. The working directories are the live
// ones, this shell's included.
static const char *refusal(shell_t *sh, const char *path, bool recursive, bool dir,
                           samepath_t in_cwd, const char **who) {
    *who = NULL;
    if (!strcmp(path, "/") || in_cwd != SAMEPATH_APART)     // rm_cwd_within(path, sh->cwd)
        return "is the current directory or above it";
    if (!recursive && !dir)
        return NULL;                        // a file: no one works in it
    // Not someone's home, though they aren't in it: `rm -r ~`, meant for a file called ~ (#1771)
    if (dir && is_home(sh, path, shell_login_uid(sh), shell_login_user(sh)))
        return "is your home directory or above it";
    if (dir && shell_uid(sh) != shell_login_uid(sh) &&
        is_home(sh, path, shell_uid(sh), shell_user(sh)))
        return "is root's home directory or above it";
    // A directory, even an empty one without -r (`rm *` reaches every one): not one another
    // session or script works in, nor one another rm -r's walk has open.
    const char *why = rm_cwd_refusal(sh, path, who);
    if (why)
        return why;
    for (int i = 0; i < RM_RUNNING_MAX; i++)
        if (running[i] && (rm_cwd_within(files_cred(sh), path, running[i]->top) ||
                            rm_cwd_within(files_cred(sh), running[i]->top, path)))
            return "another rm -r is deleting it, or a tree around it";
    return NULL;
}

// fs_stat() as `who`, and whether `path` is a directory. Not inlined: its fs_stat_t is on the
// stack only while it runs, not beside rm_path()'s samepath_stat_t.
static __attribute__((noinline)) fs_err_t stat_dir(const fs_cred_t *who, const char *path,
                                                   bool *dir) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *dir = err == FS_OK && st.kind == FS_KIND_DIR;
    return err;
}

// Nothing is at the path: no failure with -f.
static bool not_there(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// One path: deleted now, or (-r, a directory) its tree started in j->tree.
static void rm_path(shell_t *sh, rm_job_t *rj, const char *arg) {
    char path[PATH_LEN];
    const char *me = rj->only_dirs ? "rmdir" : "rm";
    if (!path_resolve(rj->dir, arg, path, sizeof(path))) {
        say(sh, true, me, ": ", arg, ": path too long", NULL);
        shell_job_failed(sh);
        return;
    }
    // Nothing is removed by the name "." or "..": `rm -r d/typo/..` would take all of d, ".."
    // being taken off as text.
    if (path_ends_in_dots(arg)) {
        say(sh, true, me, ": ", arg, ": '.' and '..' can't be removed", NULL);
        shell_job_failed(sh);
        return;
    }
    fs_err_t walk = asdir_dots(files_cred(sh), rj->dir, arg);
    if (rj->force && not_there(walk))
        return;
    if (walk != FS_OK) {
        say(sh, true, me, ": ", arg, ": ", fs_strerror(walk), NULL);
        shell_job_failed(sh);
        return;
    }
    // One look at the path answers both "is it the working directory or above it" and "what
    // is it" (#1011: in a large directory each lookup scans it). Not found (or too long to
    // compare), fs_stat() says why, as f_stat() did.
    samepath_stat_t ps = {0};
    samepath_t in_cwd = strcmp(path, "/") ? samepath_move_stat(files_cred(sh), path, sh->cwd, &ps,
                                                                NULL)
                                          : SAMEPATH_INSIDE;
    fs_err_t err = FS_OK;
    bool dir = ps.found && ps.st.kind == FS_KIND_DIR;
    if (!ps.found)
        err = stat_dir(files_cred(sh), path, &dir);
    if (err == FS_OK && !dir && path_names_dir(arg))
        err = FS_NOTDIR;                    // `rm x/`, x a file: nothing is removed
    if (err == FS_OK && !dir && rj->only_dirs)
        err = FS_NOTDIR;
    const char *who;
    const char *why = refusal(sh, path, rj->recursive, dir, in_cwd, &who);
    if (why) {
        say(sh, true, me, ": ", arg, ": ", why, who ? " (" : "", who ? who : "", who ? ")" : "",
            NULL);
        shell_job_failed(sh);
        return;
    }
    if (err == FS_OK && dir && rj->recursive) {
        int slot = -1;
        for (int i = 0; i < RM_RUNNING_MAX && slot < 0; i++)
            if (!running[i])
                slot = i;
        rmr_job_t *j = slot < 0 ? NULL : heap_zalloc(HEAP_FILES, sizeof(*j));
        if (!j) {
            say(sh, true, me, ": ", arg, ": out of memory", NULL);
            shell_job_failed(sh);
            return;
        }
        walk_start(&j->walk, files_cred(sh), path); // fits: path_resolve() kept it under
                                                    // PATH_LEN
        strcpy(j->top, path);
        snprintf(j->arg, sizeof(j->arg), "%s", arg);
        j->verbose = rj->verbose;
        running[slot] = j;
        rj->tree = j;
        return;
    }
    if (err == FS_OK) {
        files_note_change(sh, path);        // refusal() asked the rule; this is the removal
        err = fs_remove(files_cred(sh), path);
    }
    if (err == FS_OK) {
        if (rj->verbose)
            say(sh, false, "deleted ", path, dir ? "/" : "", NULL);
        return;
    }
    if (rj->force && not_there(err))
        return;
    why = fs_strerror(err);
    bool full = err == FS_NOTEMPTY;
    say(sh, true, me, ": ", arg, ": ", why, full ? " (rm -r deletes it and what's in it)" : "",
        NULL);
    shell_job_failed(sh);
}

static bool rm_end(rm_job_t *j) {
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j);
    return false;
}

// Stopped between entries (Ctrl-C, the card changed): the tree being deleted says how far it
// got; the paths not reached are said as a count.
static bool rm_stop(shell_t *sh, rm_job_t *j, const char *why) {
    if (j->tree)
        tree_end(sh, j->tree, why);         // (it fails the command)
    else
        shell_job_failed(sh);
    int rest = j->n - j->next;
    if (rest > 0) {
        char c[48];
        plural(c, sizeof(c), (unsigned)rest, "path", "paths");
        say(sh, true, j->only_dirs ? "rmdir" : "rm", ": stopped (", why, "): ", c, " not reached", NULL);
    }
    return rm_end(j);
}

static bool rm_step(shell_t *sh, void *arg, bool cancel) {
    rm_job_t *j = arg;
    if (cancel)
        return rm_stop(sh, j, shell_stop_reason(sh));
    if (files_card_changed(j->hold))
        return rm_stop(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();             // paths until one starts a tree
    int k = 0;
    for (; j->next < j->n && !j->tree && k < RM_STEP &&
           loop_step_more(t0, time_us_64(), STEP_US, (unsigned)k);
         k++) {
        if (!shell_job_room(sh, LINE_MAX))
            return true;                    // wait for the client to read
        rm_path(sh, j, j->names[j->next++]);
    }
    if (j->tree && k > 1) {
        shell_job_ready(sh);                // the tree starts next step: no sleep (#1079)
        return true;                        // paths took this step: the tree starts next one
    }
    if (j->tree) {                          // the tree: a step's work, from its first step
        if (tree_step(sh, j->tree))
            return true;
        j->tree = NULL;
    }
    if (j->next < j->n) {
        shell_job_ready(sh);                // more paths ready: no sleep (#1079)
        return true;
    }
    return rm_end(j);
}

// rm, and rmdir: rm without -r that takes directories only.
static void rm_start(shell_t *sh, int argc, char **argv, bool only_dirs) {
    const char *me = only_dirs ? "rmdir" : "rm", *usage = only_dirs ? RMDIR_USAGE : USAGE;
    bool recursive = false, verbose = false, force = false;
    options_t o;
    options_begin(&o, argc, argv, only_dirs ? "v" : "rRvf");
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            files_bad_option(sh, me, o.why, usage);
            return;
        }
        recursive |= c == 'r' || c == 'R';
        verbose |= c == 'v';
        force |= c == 'f';
    }
    int i = o.at;
    if (force && i == argc)
        return;                             // nothing to remove, as on Linux
    bool ok = i < argc;                     // a path, none empty
    for (int k = i; ok && k < argc; k++)
        ok = *argv[k] != '\0';
    if (!ok) {
        shell_eprintf(sh, "usage: %s\n", usage);
        shell_job_misused(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                             // (it said why, and failed the command)
    rm_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    char **copy = j ? files_copy_names(argc - i, (const char *const *)argv + i) : NULL;
    if (!copy) {
        shell_eprintf(sh, "%s: out of memory\n", me);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = copy;
    j->n = argc - i;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    j->recursive = recursive;
    j->verbose = verbose;
    j->force = force;
    j->only_dirs = only_dirs;
    j->hold = files_hold();
    shell_run_job(sh, rm_step, j);
}

static void run_rm(shell_t *sh, int argc, char **argv) { rm_start(sh, argc, argv, false); }
static void run_rmdir(shell_t *sh, int argc, char **argv) { rm_start(sh, argc, argv, true); }

const shell_cmd_t rm_commands[] = {
    {"rm", NULL, run_rm, NULL, SHELL_PATH | SHELL_GLOB},
    {"rmdir", NULL, run_rmdir, NULL, SHELL_PATH | SHELL_GLOB | SHELL_DIR},
    {0},
};
