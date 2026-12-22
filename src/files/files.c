// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File commands on the SD card: ls, cd, pwd, cat, cp, mv, mkdir, echo (rm: rm.c).
//
// Anything that can take long (listing a big directory, printing or copying a file) runs as a
// shell job: a bounded amount of work per main-loop pass, so SSH sessions, the console and the
// watchdog keep going, and Ctrl-C cancels. Output is sized by the channel's free space, so a slow
// SSH client slows the command down instead of losing output. Each shell has its own working
// directory. The commands reach the card through the file layer (src/fs), as their shell
// (files_cred()); the layer's open-file table (fs/fs_table.h) refuses to open, delete or rename a
// file another job has open for writing (FS_BUSY).

#include "files/files.h"
#include "files/partname.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/modes.h"
#include "files/path.h"
#include "files/rm.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/complete.h"
#include "shell/fileform.h"
#include "time/tzshow.h"

#define PATH_LEN     256        // a path of up to 255 bytes, and its NUL
#define STEP_US      20000      // work per job step before letting the main loop run
#define COPY_CHUNK   4096
#define CP_MADE_MAX  256        // sources of one cp at most: a line's words (GLOB_WORDS_MAX)
#define LS_LINE_MAX  (PATH_LEN + TZSHOW_LEN + 64)  // -l's mode and names, size, date, name, "/"
#define TAB_DIR_MAX  256        // directory entries Tab reads at most (it blocks the main loop)
#define SYNC_US      1000000    // a file being written is synced at most this often (files.h)

// Jobs and SFTP handles with open files or directories, on the card of `holders_card`.
static int holders;
static files_card_t holders_card;

files_card_t files_card(void) {
    return fs_card_id();
}

files_card_t files_card_last(void) {
    return fs_card_last();
}

bool files_card_changed(files_card_t card) {
    fs_card_t now = fs_card_id();           // 0: none mounted
    return !now || now != card;
}

// Holds taken on an older card stop counting once another mount happened (files.h), and while no
// card is mounted (a card dropped: their files went with it; `sd format` and `sd unmount` look
// before they mount, Reviewer's review of #453).
static void holders_follow_card(void) {
    if (holders_card != fs_card_id()) {
        holders_card = fs_card_id();
        holders = 0;
    }
    if (!sdcard_mounted())
        holders = 0;
}

bool files_busy(void) {
    holders_follow_card();
    return holders > 0;
}

int files_holders(void) {
    holders_follow_card();
    return holders;
}

files_hold_t files_hold(void) {
    holders_follow_card();
    holders++;
    return holders_card;
}

void files_release(files_hold_t hold) {
    holders_follow_card();
    if (hold == holders_card && holders > 0)
        holders--;
}

// The command word of the line the shell is running, for the record: the first word of the job's
// line (a background job has its own, parked with it).
static void line_command(const shell_t *sh, char *out, size_t size) {
    const char *line = sh->job.pipe.name;
    size_t n = strcspn(line, " ");
    if (n)
        snprintf(out, size, "%.*s", (int)(n < size - 1 ? n : size - 1), line);
    else
        snprintf(out, size, "a command");
}

void files_note_change(shell_t *sh, const char *path) {
    if (!sh || !shell_is_root(sh) || !path_is_protected(path))
        return;
    uint16_t h = 5381;
    for (const char *c = path; *c; c++)
        h = (uint16_t)(h * 33u + (unsigned char)*c);
    char cmd[24];
    line_command(sh, cmd, sizeof(cmd));
    if (sh->rec_line == sh->lines) {
        if (sh->rec_hash == h || sh->rec_more)
            return;                         // the same path again, or "more" was said
        sh->rec_more = true;
        shell_log_change(sh, "files: %s: changing more protected paths in the same line (%.100s)",
                         cmd, path);
        return;
    }
    sh->rec_line = sh->lines;
    sh->rec_hash = h;
    sh->rec_more = false;
    shell_log_change(sh, "files: %s: changing %.150s", cmd, path);
}

// --- credentials (docs/design/users.md §7) --------------------------------------------------
//
// A credential is a user's uid and, by the rule shell_user_is_root(), the flag. They are fixed
// records: jobs keep the pointer files_cred() gave them (a download, a mail sync, a tree walk, a
// Lua script) and can outlive the shell that started them, so a pointer must never dangle. Root's
// flagged one (FS_ROOT) and the unprivileged one (FS_USER, "nobody") are the layer's own. The
// others, one per uid that has asked, are made when first asked and kept to the restart, in a
// table that never shrinks. A removed user's record (files_cred_removed()) becomes "nobody"'s,
// uid 65534 and no flag, so whatever still holds it goes on as nobody and never as the user; the
// slot stays taken and its uid is given no record again (files_cred_own() is NULL for it, and
// files_cred_of() FS_USER): uids are not reused while a configuration lives, and one reused after
// `config reset` waits for the restart, as a full table does.
//
// A full table gives out FS_USER, to a uid it has no room for: it fails safe, never to another
// user's record and never to root's. A login asks files_cred_own() instead and is refused when
// there is no record (permissions.md §8): a user must never act as "nobody". It takes more users than this ever to have logged in since
// the board started (7 at a time, and a uid only comes back with `config reset`).
//
// A record also carries its user's groups (groups.md §3.1); files_cred_groups_changed() refreshes
// them all in place.
//
// Only core 0 asks and changes them (the shells, SFTP, cron, `user del`, and lua_host.c for core
// 1's script, whose file calls core 0 serves).
#define CRED_TABLE_MAX 16

static fs_cred_t cred_table[CRED_TABLE_MAX];
static uint16_t cred_uid[CRED_TABLE_MAX];       // whose each record is: kept when it is removed
static bool cred_gone[CRED_TABLE_MAX];          // its user removed: the record is nobody's
static unsigned cred_used;

// The groups of the uid's record, from the configuration (files_user_groups()): at most
// FS_CRED_GROUPS_MAX, whatever it answers. Only an ordinary user's record has any.
static void cred_fill_groups(fs_cred_t *c) {
    uint16_t gids[FS_CRED_GROUPS_MAX] = { 0 };
    unsigned n = files_user_groups(c->uid, gids);
    if (n > FS_CRED_GROUPS_MAX)
        n = FS_CRED_GROUPS_MAX;
    memset(c->groups, 0, sizeof(c->groups));
    memcpy(c->groups, gids, n * sizeof(gids[0]));
    c->ngroups = (uint8_t)n;
}

const fs_cred_t *files_cred_own(uint16_t uid) {
    if (shell_user_is_root(uid))
        return &FS_ROOT;
    if (uid == SHELL_UID_NOBODY)
        return &FS_USER;
    for (unsigned i = 0; i < cred_used; i++)
        if (cred_uid[i] == uid)
            return cred_gone[i] ? NULL : &cred_table[i];
    if (cred_used == CRED_TABLE_MAX)
        return NULL;
    cred_uid[cred_used] = uid;
    cred_gone[cred_used] = false;
    fs_cred_t *c = &cred_table[cred_used++];
    // gid = uid (users.md §4.1), and the groups it has now (groups.md §3.1). No flag: that is
    // FS_ROOT's alone.
    *c = (fs_cred_t){ .uid = uid, .gid = uid, .flags = 0, .owner = FS_OWNER_CORE0 };
    cred_fill_groups(c);
    return c;
}

// The groups changed (`group add`, `del`, `join`, `leave`, `user del`, groups.md §3.1): every
// record is refreshed in place, so whatever holds a pointer to one (a shell, its jobs, an SFTP
// session, a Lua script) tests the new groups at its next check. A removed user's record stays
// empty. A copy taken by value (a stage) keeps what it had for its one operation.
void files_cred_groups_changed(void) {
    for (unsigned i = 0; i < cred_used; i++)
        if (!cred_gone[i])
            cred_fill_groups(&cred_table[i]);
}

void files_cred_removed(uint16_t uid) {
    for (unsigned i = 0; i < cred_used; i++)
        if (cred_uid[i] == uid && !cred_gone[i]) {
            cred_gone[i] = true;
            // No groups either: the record is nobody's, and nobody is in none.
            cred_table[i] = (fs_cred_t){ .uid = FS_UID_NOBODY, .gid = FS_UID_NOBODY, .flags = 0,
                                         .owner = FS_OWNER_CORE0, .ngroups = 0 };
        }
}

const fs_cred_t *files_cred_of(uint16_t uid) {
    const fs_cred_t *c = files_cred_own(uid);
    return c ? c : &FS_USER;
}

// A shell's: its user's, on whatever channel (root's over SSH too: decision 6). No shell (the
// firmware's own jobs) is nobody, and so is a shell that was never bound to a
// channel: a zeroed shell_t has uid 0, and it is no one's (the same shells shell_is_root()
// refuses).
const fs_cred_t *files_cred(const shell_t *sh) {
    return sh && sh->io ? files_cred_of(sh->uid) : &FS_USER;
}

void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap) {
    snprintf(out, cap, "/");
    if (shell_user_is_root(uid) || uid == SHELL_UID_NOBODY || !name || !name[0])
        return;
    const fs_cred_t *who = files_cred_own(uid);
    char home[48];
    snprintf(home, sizeof(home), "%s/%s", CARD_HOME, name);
    // As the user: refused on a card that isn't adopted (fs.h), so "/" there. Only a home that is
    // theirs: one left to someone else (permissions.md §5) is root's to settle.
    fs_stat_t *st = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*st));
    if (who && st && fs_stat(who, home, st) == FS_OK && st->kind == FS_KIND_DIR && st->uid == uid &&
        strlen(home) < cap)
        snprintf(out, cap, "%s", home);
    if (st)
        heap_release(HEAP_FILES, st);
}

// --- helpers ---------------------------------------------------------------------------------

void files_put_name(shell_t *sh, int err, const char *name) {
    void (*put)(shell_t *, const char *, size_t) = err ? shell_ewrite : shell_write;
    for (const char *run = name;; run++) {
        const char *p = run;
        while (*p && (unsigned char)*p >= 0x20 && *p != 0x7f)
            p++;
        if (p > run)
            put(sh, run, (size_t)(p - run));
        if (!*p)
            return;
        put(sh, "?", 1);
        run = p;
    }
}

void files_say(shell_t *sh, int err, ...) {
    void (*put)(shell_t *, const char *, size_t) = err ? shell_ewrite : shell_write;
    va_list ap;
    va_start(ap, err);
    for (const char *p; (p = va_arg(ap, const char *));)
        if (!strcmp(p, "\n"))
            put(sh, p, 1);
        else
            files_put_name(sh, err, p);
    va_end(ap);
    put(sh, "\n", 1);
}

void files_part_exists(shell_t *sh, const char *cmd, const char *part) {
    files_say(sh, true, cmd, ": ", part, ": exists (move or remove it)", NULL);
}

// Resolve an argument against the shell's working directory and make sure the card is mounted.
static bool resolve(shell_t *sh, const char *arg, char *out) {
    if (!path_resolve(sh->cwd, arg ? arg : "", out, PATH_LEN)) {
        shell_eprintf(sh, "path too long\n");
        shell_job_failed(sh);
        return false;
    }
    return sdcard_mount(sh);                // says why, and fails the command, if it can't
}

// What is at `path`, looked up as `who`: its kind (fs_kind_t), or -1 if the lookup failed (no
// such name, or any other reason, as a failed f_stat() was taken before). Not inlined: the
// fs_stat_t (288 bytes) is this frame's alone, not its callers', which go on to deeper calls.
static __attribute__((noinline)) int kind_at(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK ? st.kind : -1;
}

static bool is_dir(const fs_cred_t *who, const char *path) {
    if (!strcmp(path, "/"))
        return true;                // not looked up (FatFs's f_stat() refused it)
    return kind_at(who, path) == FS_KIND_DIR;
}

// cp/mv to a directory: the destination is <dir>/<basename of the source>. Unless that directory
// is the source itself (`mv docs docs`): then the destination stays, and is refused as the same
// (#492).
// Also gives samepath_move(src, the final dst) (same) and what it found of src (ss), from the
// lookups it makes anyway: in a large directory each lookup scans it (#1011).
static bool into_dir(shell_t *sh, const char *src, char *dst, samepath_t *same,
                     samepath_stat_t *ss) {
    samepath_stat_t ds;
    *same = samepath_move_stat(files_cred(sh), src, dst, ss, &ds);
    // As is_dir(dst): a path too long to compare is looked up by itself.
    bool dir = *same == SAMEPATH_TOO_LONG ? is_dir(files_cred(sh), dst)
                                          : ds.found && ds.st.kind == FS_KIND_DIR;
    if (!dir || *same == SAMEPATH_SAME)
        return true;
    char d[PATH_LEN];
    strcpy(d, dst);
    if (!path_join(d, path_basename(src), dst, PATH_LEN)) {
        shell_eprintf(sh, "path too long\n");
        shell_job_failed(sh);
        return false;
    }
    *same = samepath_move_stat(files_cred(sh), src, dst, ss, NULL);
    return true;
}

// The command's path arguments are its words (a quoted name may hold spaces): between `min`
// and `max` of them, none empty, or say the usage line and return false.
static bool path_args(shell_t *sh, int argc, char **argv, int min, int max, const char *usage) {
    bool ok = argc - 1 >= min && argc - 1 <= max;
    for (int i = 1; ok && i < argc; i++)
        ok = *argv[i] != '\0';
    if (!ok) {
        shell_eprintf(sh, "usage: %s\n", usage);
        shell_job_failed(sh);
    }
    return ok;
}

// The jobs here keep their files hold in `*hold` (a field of theirs).
static void job_start(shell_t *sh, shell_job_fn step, void *arg, files_hold_t *hold) {
    *hold = files_hold();
    shell_run_job(sh, step, arg);
}

static bool job_done(void *arg, files_hold_t hold) {
    files_release(hold);
    heap_release(HEAP_FILES, arg);
    return false;
}

// Names come from the card: keep control characters (escape sequences) off the terminal.
static const char *printable(char *name) {
    for (char *p = name; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *p = '?';
    return name;
}

// Is a sync due (files_sync_if_due())? If so, *synced_at is now.
static bool sync_due(uint64_t *synced_at) {
    uint64_t now = time_us_64();
    if (now - *synced_at < SYNC_US)
        return false;
    *synced_at = now;
    return true;
}

fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at) {
    return sync_due(synced_at) ? fs_sync(f) : FS_OK;
}

// Each directory on the way is made, or found there already. A directory that is there is FS_EXIST
// from the backend before any test of rights, so a refusal (FS_ACCES) is a real one: the caller
// may not make what is missing.
fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    char dir[PATH_LEN];
    size_t len = strlen(path);
    if (path[0] != '/' || len >= sizeof(dir))
        return FS_INVAL;
    for (size_t i = 1; i <= len; i++) {
        if (path[i] != '/' && (path[i] != '\0' || !self))
            continue;
        memcpy(dir, path, i);
        dir[i] = '\0';
        fs_err_t err = fs_mkdir(who, dir);
        if (err == FS_EXIST) {
            fs_stat_t st;
            fs_err_t found = fs_stat(who, dir, &st);
            if (found == FS_OK && st.kind != FS_KIND_DIR)
                return FS_EXIST;            // a file in the way
        } else if (err != FS_OK) {
            return err;
        }
    }
    return FS_OK;
}

// Replacing a file (`replace`, and `dest` exists) moves it aside first, so that whichever step
// fails, neither the old file nor the new one is lost:
//   1. dest -> dest.old (old_name(): a long name is cut like the .part's, #883). An existing
//      dest.old is never overwritten: the layer refuses to rename onto it (FS_EXIST), and that is
//      a failure of this step. On failure the new file stays in the .part, and both names are
//      printed (FILES_KEPT).
//   2. part -> dest. On failure dest.old is renamed back to dest (FILES_NOT_INSTALLED, the
//      caller deletes the .part); if even that fails, the old file is at dest.old and the new
//      one in the .part, and both are printed (FILES_KEPT).
//   3. dest.old removed; if that fails it is only said (the new file is in place).
// Without an old file only step 2 runs, and its failure is FILES_NOT_INSTALLED.
// The words are fs_strerror()'s.
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what,
                                   const char *part, const char *dest, bool replace,
                                   const char **why) {
    const fs_cred_t *who = files_cred(sh);
    fs_stat_t st;
    char old[PATH_LEN + 8];     // <dest>.old (old_name(): a name too long for it cut first)
    bool aside = false;
    fs_err_t err;
    if (fs_stat(who, dest, &st) == FS_OK) {
        if (st.kind == FS_KIND_DIR) {
            *why = "is a directory";
            return FILES_NOT_INSTALLED;
        }
        if (!replace) {
            *why = "exists (-f replaces it)";
            return FILES_NOT_INSTALLED;
        }
        if (!old_name(old, sizeof(old), dest)) {
            *why = "path too long";
            return FILES_NOT_INSTALLED;
        }
        err = fs_rename(who, dest, old, 0);
        if (err != FS_OK) {
            files_say(sh, true, cmd, ": ", dest, ": can't move it aside to ", old, ": ",
                      fs_strerror(err), NULL);
            files_say(sh, true, cmd, ": the ", what, " is in ", part, NULL);
            *why = "not replaced";
            return FILES_KEPT;
        }
        aside = true;
    }
    err = fs_rename(who, part, dest, 0);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        if (aside && fs_rename(who, old, dest, 0) != FS_OK) {
            files_say(sh, true, cmd, ": the old file is in ", old, NULL);
            files_say(sh, true, cmd, ": the ", what, " is in ", part, NULL);
            return FILES_KEPT;
        }
        return FILES_NOT_INSTALLED;
    }
    if (aside && (err = fs_remove(who, old)) != FS_OK)
        files_say(sh, true, cmd, ": ", old, ": ", fs_strerror(err),
                  " (the old file; remove it by hand)", NULL);
    *why = NULL;
    return FILES_INSTALLED;
}

// --- ls ----------------------------------------------------------------------------------------

// The paths one after another (#986): a file's line, or a directory's listing, under a
// `<path>:` heading when there are several (GNU ls's). A path that can't be listed is reported
// and the rest still listed; the job then ends as failed.
typedef struct {
    fs_dir_t dir;
    bool open;                  // dir is names[next]'s listing
    bool shown;                 // something was listed: a blank line before a heading
    bool after_dir;             // a listing just ended: a blank line before a file's line
    int next, n;                // names[next] is listed next, of n
    char **names;               // as typed, copied (files_copy_names())
    char cwd[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    bool lng;                   // -l: mode, owner and group on each line
    unsigned files, dirs;
    uint64_t bytes;
    files_hold_t hold;          // the files hold (files.h), given back at the end
} ls_job_t;

typedef enum { LS_SHOWN, LS_FAILED, LS_NOT_FILE } ls_file_t;

// The users table's name for a uid (modes.c, from the configuration); without it, the number.
__attribute__((weak)) const char *files_user_name(uint16_t uid) {
    (void)uid;
    return NULL;
}

__attribute__((weak)) int files_user_uid(const char *name) {
    (void)name;
    return -1;
}

__attribute__((weak)) const char *files_group_name(uint16_t gid) {
    (void)gid;
    return NULL;
}

// The gids of the groups a user belongs to, for a credential (modes.c); none without it.
__attribute__((weak)) unsigned files_user_groups(uint16_t uid, uint16_t *gids) {
    (void)uid;
    (void)gids;
    return 0;
}

__attribute__((weak)) int files_group_gid(const char *name) {
    (void)name;
    return -1;
}

// `ls -l`'s columns before the size: "drwxr-xr-x  alice     alice     ". A uid that is no user's
// shows as its number, and a gid that is neither a user's nor a group's.
static void ls_long_head(const fs_stat_t *st, char *buf, size_t n) {
    char mode[11], owner[8], group[8];
    modes_text(st->mode, st->kind, mode);
    const char *on = files_user_name(st->uid), *gn = files_group_name(st->gid);
    if (!on)
        snprintf(owner, sizeof owner, "%u", (unsigned)st->uid);
    if (!gn)
        snprintf(group, sizeof group, "%u", (unsigned)st->gid);
    snprintf(buf, n, "%s  %-8s  %-8s  ", mode, on ? on : owner, gn ? gn : group);
}

// One path's line (a file, after `before`), or its error. NOT_FILE for a directory, which the
// caller lists. One lookup, as the shell: a directory, a file's line and the error all come from
// it (the root, which isn't looked up, is a directory). Not inlined: the fs_stat_t (288 bytes)
// is this frame's alone, not under the caller's opendir.
static __attribute__((noinline)) ls_file_t ls_file(shell_t *sh, const char *arg,
                                                   const char *path, const char *before,
                                                   bool lng) {
    if (!strcmp(path, "/"))
        return LS_NOT_FILE;
    fs_stat_t st;
    fs_err_t err = fs_stat(files_cred(sh), path, &st);
    if (err == FS_OK && st.kind == FS_KIND_DIR)
        return LS_NOT_FILE;
    if (err != FS_OK) {
        files_say(sh, true, "ls: ", arg, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
        return LS_FAILED;
    }
    char head[32], lhead[64] = "", date[TZSHOW_LEN] = "";
    snprintf(head, sizeof(head), "%12llu  ", (unsigned long long)st.size);
    if (lng) {
        ls_long_head(&st, lhead, sizeof lhead);
        tzshow(st.mtime, TZSHOW_DATE_TIME | TZSHOW_PAD, date, sizeof(date));
    }
    files_say(sh, false, before, lhead, head, date, lng ? "  " : "", printable(st.name), NULL);
    return LS_SHOWN;
}

// names[next]: open it to list (a heading first when there are several, after a blank line
// when something was shown, as GNU ls), or show a file's line, or say why not and go past it.
// One path a call, so each takes one of ls_step()'s entries, with room checked for it. Not
// inlined: its path buffer is not on ls_step()'s frame under ls_entry().
static __attribute__((noinline)) void ls_open_next(shell_t *sh, ls_job_t *j) {
    const char *arg = j->names[j->next];
    char path[PATH_LEN];
    if (!path_resolve(j->cwd, arg, path, PATH_LEN)) {
        files_say(sh, true, "ls: ", arg, ": path too long", NULL);
        shell_job_failed(sh);
        j->next++;
        return;
    }
    ls_file_t r = ls_file(sh, arg, path, j->after_dir ? "\n" : "", j->lng);
    if (r != LS_NOT_FILE) {
        if (r == LS_SHOWN)
            j->shown = true, j->after_dir = false;
        j->next++;
        return;
    }
    fs_err_t err = fs_opendir(&j->dir, files_cred(sh), path);
    if (err != FS_OK) {
        files_say(sh, true, "ls: ", arg, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
        j->next++;
        return;
    }
    if (j->n > 1)
        files_say(sh, false, j->shown ? "\n" : "", arg, ":", NULL);
    j->shown = true;
    j->after_dir = false;
    j->open = true;
    j->files = j->dirs = 0;
    j->bytes = 0;
}

// The open listing's next entry: its line, or the listing's end (its summary, or why it was
// cut). Not inlined: the fs_stat_t (288 bytes) and the line's buffers are this frame's, not
// ls_step()'s, which also calls ls_open_next() and its lookups.
static __attribute__((noinline)) void ls_entry(shell_t *sh, ls_job_t *j) {
    fs_stat_t st;
    fs_err_t err = fs_readdir(&j->dir, &st);
    if (err != FS_OK || !st.name[0]) {
        if (err != FS_OK) {                         // a cut listing has no summary
            files_say(sh, true, "ls: ", j->names[j->next], ": ", fs_strerror(err), NULL);
            shell_job_failed(sh);
        } else {
            shell_printf(sh, "%u files, %u directories, %llu bytes\n", j->files, j->dirs,
                         (unsigned long long)j->bytes);
        }
        fs_closedir(&j->dir);
        j->open = false;
        j->after_dir = true;
        j->next++;
        return;
    }
    // Every entry has its date, a file being written too (the inode holds it from the start),
    // and 0 is one (1970-01-01). The card keeps UTC; shown in the saved zone (#672).
    char date[TZSHOW_LEN];
    tzshow(st.mtime, TZSHOW_DATE_TIME | TZSHOW_PAD, date, sizeof(date));
    char head[32 + TZSHOW_LEN];     // size and date; the name after it, whole (#884)
    char lhead[64] = "";            // -l: mode, owner and group (16 bytes each, at most)
    if (j->lng)
        ls_long_head(&st, lhead, sizeof lhead);
    if (st.kind == FS_KIND_DIR) {
        snprintf(head, sizeof(head), "%12s  %s  ", "<dir>", date);
        files_say(sh, false, lhead, head, printable(st.name), "/", NULL);
        j->dirs++;
    } else {
        snprintf(head, sizeof(head), "%12llu  %s  ", (unsigned long long)st.size, date);
        files_say(sh, false, lhead, head, printable(st.name), NULL);
        j->files++;
        j->bytes += st.size;
    }
}

static bool ls_step(shell_t *sh, void *arg, bool cancel) {
    ls_job_t *j = arg;
    bool finished = cancel;
    for (int i = 0; !finished && i < 16; i++) {     // up to 16 entries per pass
        if (!shell_job_room(sh, LS_LINE_MAX))
            return true;                            // wait for the client to read
        if (!j->open) {
            if (j->next >= j->n)
                finished = true;
            else
                ls_open_next(sh, j);
            continue;
        }
        ls_entry(sh, j);
    }
    if (!finished) {
        shell_job_ready(sh);                        // more entries ready: no sleep (#1079)
        return true;
    }
    if (j->open)                                    // cancelled
        fs_closedir(&j->dir);
    heap_release(HEAP_FILES, (void *)j->names);
    return job_done(j, j->hold);
}

// ls over n paths (none: the working directory); lng: -l.
static void cmd_ls(shell_t *sh, int n, const char *const *paths, bool lng) {
    static const char *const here[] = {""};
    if (!sdcard_mount(sh))                  // says why, and fails the command
        return;
    if (n == 1) {                           // a file alone: its line, no job (as before)
        char path[PATH_LEN];
        if (!resolve(sh, paths[0], path))
            return;
        ls_file_t r = ls_file(sh, paths[0], path, "", lng);
        if (r != LS_NOT_FILE)
            return;
    }
    ls_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    char **copy = j ? files_copy_names(n ? n : 1, n ? paths : here) : NULL;
    if (!copy) {
        shell_eprintf(sh, "ls: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = copy;
    j->n = n ? n : 1;
    j->lng = lng;
    snprintf(j->cwd, sizeof(j->cwd), "%s", sh->cwd);
    job_start(sh, ls_step, j, &j->hold);
}

// --- cd / pwd / mkdir / mv / echo ---------------------------------------------------------

static void cmd_cd(shell_t *sh, const char *arg) {
    // A command always has its shell. Said for clang's analyzer: files_cred() below accepts no
    // shell (SFTP, Lua), and without this it takes that test as a sign sh may be NULL here.
    assert(sh);
    char path[PATH_LEN];
    char home[SHELL_PATH_MAX];
    if (!arg)                           // `cd` alone: the user's home ("/" for root, no card)
        files_home_dir(sh->uid, sh->user, home, sizeof(home));
    if (!resolve(sh, arg ? arg : home, path))
        return;
    if (strlen(path) >= sizeof(sh->cwd)) {
        shell_eprintf(sh, "cd: path too long (%u characters at most)\n",
                     (unsigned)sizeof(sh->cwd) - 1);
        shell_job_failed(sh);
        return;
    }
    if (!is_dir(files_cred(sh), path)) {
        shell_eprintf(sh, "cd: %s: no such directory\n", arg ? arg : path);
        shell_job_failed(sh);
        return;
    }
    strcpy(sh->cwd, path);
}

// "cp: stopped (Ctrl-C): 3 sources not reached"
static void not_reached(shell_t *sh, const char *cmd, const char *why, int rest,
                        const char *one, const char *many) {
    if (rest <= 0)
        return;
    char c[48];
    snprintf(c, sizeof(c), "%d %s", rest, rest == 1 ? one : many);
    files_say(sh, true, cmd, ": stopped (", why, "): ", c, " not reached", NULL);
}

// mkdir <dir>...: a job, MKDIR_STEP directories a step. One fs_mkdir() in a large directory is a
// scan, a cluster taken and that cluster cleared: a line of 256 of them (globbing, #987) mustn't
// hold the main loop past the watchdog. A directory that can't be made is reported and the rest
// still made; the command then fails, as POSIX mkdir does. Ctrl-C stops between directories.
#define MKDIR_STEP 4

typedef struct {
    char **names;               // as typed, copied (files_copy_names(), globbing.md §4.6)
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    int n, next;
    files_hold_t hold;          // the files hold (files.h), given back at the end
} mkdir_job_t;

static void mkdir_one(shell_t *sh, const char *dir, const char *arg) {
    char path[PATH_LEN];
    if (!path_resolve(dir, arg, path, sizeof(path))) {
        files_say(sh, true, "mkdir: ", arg, ": path too long", NULL);
        shell_job_failed(sh);
        return;
    }
    files_note_change(sh, path);
    fs_err_t err = fs_mkdir(files_cred(sh), path);
    if (err != FS_OK) {
        files_say(sh, true, "mkdir: ", arg, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
    }
}

static bool mkdir_step(shell_t *sh, void *arg, bool cancel) {
    mkdir_job_t *j = arg;
    const char *stop = cancel ? shell_stop_reason(sh)
                       : files_card_changed(j->hold) ? FILES_CARD_CHANGED : NULL;
    uint64_t t0 = time_us_64();
    for (int k = 0; !stop && j->next < j->n && k < MKDIR_STEP &&
                    loop_step_more(t0, time_us_64(), STEP_US, (unsigned)k);
         k++) {
        if (!shell_job_room(sh, 2 * PATH_LEN))
            return true;                    // wait for the client to read
        mkdir_one(sh, j->dir, j->names[j->next++]);
    }
    if (stop) {
        not_reached(sh, "mkdir", stop, j->n - j->next, "directory", "directories");
        shell_job_failed(sh);
    } else if (j->next < j->n) {
        return true;
    }
    heap_release(HEAP_FILES, (void *)j->names);
    return job_done(j, j->hold);
}

// cp and mv: `<from> <to>`, or `<from>... <dir>` (#987, POSIX): with several sources the last
// path must be a directory already there, or nothing is done, and each source keeps its name in
// it. Either way the paths are copied (globbing.md §4.6) and taken one at a time by a job; a
// source that fails (gone since it was matched, refused, a directory moved into itself) is
// reported, the rest still go, and the command fails. Ctrl-C stops between sources.
#define MV_STEP 4               // renames in one job step at most

// The destination for `src` (resolved), from the destination word `to`: `many` sources, always
// <dir>/<src's name>; one, into_dir()'s rule. False (said) if it can't be. With it,
// samepath_move(src, dst) (same) and what it found of src (ss).
static bool dest_for(shell_t *sh, const char *cmd, const char *cwd, const char *src,
                     const char *to, bool many, char *dst, samepath_t *same,
                     samepath_stat_t *ss) {
    if (!path_resolve(cwd, to, dst, PATH_LEN)) {
        files_say(sh, true, cmd, ": ", to, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    if (!many)
        return into_dir(sh, src, dst, same, ss);
    char dir[PATH_LEN];
    strcpy(dir, dst);
    if (!path_join(dir, path_basename(src), dst, PATH_LEN)) {
        files_say(sh, true, cmd, ": ", src, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    *same = samepath_move_stat(files_cred(sh), src, dst, ss, NULL);
    return true;
}

// `<from>... <dir>`: the destination is a directory, or nothing is done. Mounts the card first.
static bool sources_fit(shell_t *sh, const char *cmd, int argc, char **argv) {
    if (!sdcard_mount(sh))                  // says why, and fails the command
        return false;
    if (argc <= 3)
        return true;
    char dir[PATH_LEN];
    const char *to = argv[argc - 1];
    if (!path_resolve(sh->cwd, to, dir, sizeof(dir))) {
        files_say(sh, true, cmd, ": ", to, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    if (!is_dir(files_cred(sh), dir)) {
        files_say(sh, true, cmd, ": ", to, ": not a directory (several sources go into one)",
                  NULL);
        shell_job_failed(sh);
        return false;
    }
    return true;
}

typedef struct {
    char **names;               // the sources, then the destination word: copied
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    int n, next;                // sources names[0 .. n), the destination names[n]
    files_hold_t hold;          // the files hold (files.h), given back at the end
} mv_job_t;

static void mv_one(shell_t *sh, const char *cwd, const char *a, const char *b, bool many) {
    char src[PATH_LEN], dst[PATH_LEN];
    if (!path_resolve(cwd, a, src, sizeof(src))) {
        files_say(sh, true, "mv: ", a, ": path too long", NULL);
        shell_job_failed(sh);
        return;
    }
    samepath_t same;
    samepath_stat_t ss;         // what the lookups found of src: no second lookup (#1011)
    if (!dest_for(sh, "mv", cwd, src, b, many, dst, &same, &ss))
        return;
    files_note_change(sh, src);
    files_note_change(sh, dst);
    // A directory moved into itself would be lost (FatFs did so, #492; the layer refuses it as
    // FS_INVAL): `mv * d` with d among the sources, or d/sub into d/sub/x, is refused for that
    // source, in mv's own words.
    const char *refused = samepath_refusal(same);
    if (refused) {
        files_say(sh, true, "mv: ", a, ": ", refused, NULL);
        shell_job_failed(sh);
        return;
    }
    // A directory someone works in, as rm refuses it: this shell's working directory or one
    // above it (`mv ../* /x` from /a/b), another shell's, a running script's.
    // (src isn't the root, nor too long: samepath_refusal() said so above.)
    const char *who = NULL;
    if (ss.found && ss.st.kind == FS_KIND_DIR &&
        (refused = rm_cwd_refusal(sh, src, &who)) != NULL) {
        files_say(sh, true, "mv: ", a, ": ", refused, who ? " (" : "", who ? who : "",
                  who ? ")" : "", NULL);
        shell_job_failed(sh);
        return;
    }
    fs_err_t err = fs_rename(files_cred(sh), src, dst, 0);
    if (err != FS_OK) {
        // Both sides: a missing source and a taken destination fail here alike; dst is
        // resolved, so a move into a directory shows the name it would have taken.
        files_say(sh, true, "mv: ", a, " to ", dst, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
    }
}

static bool mv_step(shell_t *sh, void *arg, bool cancel) {
    mv_job_t *j = arg;
    const char *stop = cancel ? shell_stop_reason(sh)
                       : files_card_changed(j->hold) ? FILES_CARD_CHANGED : NULL;
    uint64_t t0 = time_us_64();
    for (int k = 0; !stop && j->next < j->n && k < MV_STEP &&
                    loop_step_more(t0, time_us_64(), STEP_US, (unsigned)k);
         k++) {
        if (!shell_job_room(sh, 3 * PATH_LEN))
            return true;                    // wait for the client to read
        const char *a = j->names[j->next++];
        mv_one(sh, j->dir, a, j->names[j->n], j->n > 1);
    }
    if (stop) {
        not_reached(sh, "mv", stop, j->n - j->next, "source", "sources");
        shell_job_failed(sh);
    } else if (j->next < j->n) {
        shell_job_ready(sh);                        // the next source is ready: no sleep (#1079)
        return true;
    }
    heap_release(HEAP_FILES, (void *)j->names);
    return job_done(j, j->hold);
}

static void cmd_mv(shell_t *sh, int argc, char **argv) {
    if (!path_args(sh, argc, argv, 2, argc - 1, "mv <from> <to>, mv <from>... <dir>") ||
        !sources_fit(sh, "mv", argc, argv))
        return;
    mv_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    char **copy = j ? files_copy_names(argc - 1, (const char *const *)argv + 1) : NULL;
    if (!copy) {
        shell_eprintf(sh, "mv: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = copy;
    j->n = argc - 2;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    job_start(sh, mv_step, j, &j->hold);
}

// --- tee (a pipeline stage, shell/pipe.h) -----------------------------------------------------

struct pipe_file {
    fs_file_t f;
    uint64_t synced_at;         // opened or last synced (files_sync_if_due())
    bool dirty;                 // written since then
    files_hold_t hold;          // the files hold (files.h), given back at the close
};

bool pipe_file_check(shell_t *sh, const char *name, char *path, size_t size, uint32_t *card) {
    char abs[PATH_LEN];
    if (!resolve(sh, name, abs))
        return false;
    files_note_change(sh, abs);
    if (strlen(abs) >= size) {
        shell_eprintf(sh, "path too long\n");
        return false;
    }
    if (!sdcard_mounted() && !sdcard_mount(sh))
        return false;                   // (sdcard_mount() said why)
    strcpy(path, abs);
    *card = files_card();
    return true;
}

// `path` was resolved and checked by pipe_file_check(), on `card`: a card that has gone since
// fails in fs_open(), and one put back in its place is refused here (#446). Opened as `sh`.
pipe_file_t *pipe_file_open(shell_t *sh, const char *path, bool append, uint32_t card,
                            const char **why) {
    if (files_card_changed(card)) {
        *why = FILES_CARD_CHANGED;
        return NULL;
    }
    // Small (96 B): stays in SRAM, not worth the pool (psram.md §5)
    pipe_file_t *pf = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof(*pf));
    if (!pf) {
        *why = "out of memory";
        return NULL;
    }
    fs_err_t err = fs_open(&pf->f, files_cred(sh), path,
                           FS_O_WRITE | FS_O_CREATE | (append ? FS_O_APPEND : FS_O_TRUNC));
    if (err != FS_OK) {
        *why = fs_strerror(err);
        heap_release(HEAP_FILES, pf);
        return NULL;
    }
    pf->synced_at = time_us_64();
    pf->hold = files_hold();
    return pf;
}

// A short write is FS_NOSPC (the card full), worded as FILES_FULL was.
const char *pipe_file_write(pipe_file_t *pf, const char *buf, size_t len) {
    size_t put;
    fs_err_t err = fs_write(&pf->f, buf, len, &put);
    if (err == FS_OK && len) {
        uint64_t before = pf->synced_at;
        err = files_sync_if_due(&pf->f, &pf->synced_at);
        pf->dirty = pf->synced_at == before;    // unless that write was synced
    }
    return err == FS_OK ? NULL : fs_strerror(err);
}

const char *pipe_file_tick(pipe_file_t *pf) {
    if (!pf->dirty)
        return NULL;
    uint64_t before = pf->synced_at;
    fs_err_t err = files_sync_if_due(&pf->f, &pf->synced_at);
    if (pf->synced_at != before)
        pf->dirty = false;
    return err == FS_OK ? NULL : fs_strerror(err);
}

const char *pipe_file_close(pipe_file_t *pf) {
    fs_err_t err = fs_close(&pf->f);
    files_release(pf->hold);
    heap_release(HEAP_FILES, pf);
    return err == FS_OK ? NULL : fs_strerror(err);
}

// --- cat ---------------------------------------------------------------------------------------

char **files_copy_names(int n, const char *const *names) {
    size_t bytes = (size_t)(n + 1) * sizeof(char *);
    for (int i = 0; i < n; i++)
        bytes += strlen(names[i]) + 1;
    // Line-sized work, reserved (#541): after globbing (#970) a line's names can reach tens of KB.
    char **copy = (char **)heap_alloc_or_reclaim(HEAP_FILES, bytes);
    if (!copy)
        return NULL;
    char *p = (char *)(copy + n + 1);
    for (int i = 0; i < n; i++) {
        size_t len = strlen(names[i]) + 1;
        memcpy(p, names[i], len);
        copy[i] = p;
        p += len;
    }
    copy[n] = NULL;
    return copy;
}

// The files one after another, one open at a time. A file that can't be opened or read is
// reported and the rest still printed; the job then ends as failed (shell_job_failed()), as
// POSIX cat does. A file form's (`marks`) tells the line's first stage where each file starts
// and ends (shell_file_mark()), and moves on when that stage wants no more of one.
typedef struct {
    fs_file_t f;
    bool open;                  // f is a file of names[], names[next]
    bool marks;                 // a file form's: shell_file_mark() around each file
    int next, n;                // names[next] is the file printed or opened next, of n
    const char *who;            // the command named in messages (cat, or the file form's filter)
    char **names;               // as typed, copied (files_copy_names())
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    char buf[512];
    files_hold_t hold;          // the files hold (files.h), given back at the end
} cat_job_t;

// Open names[next], or say why not and go past it. One name a call: a run of names that can't
// be opened takes a step each (cat_step()), not a burst of messages in one.
static void cat_open_next(shell_t *sh, cat_job_t *j) {
    const char *arg = j->names[j->next];
    char path[PATH_LEN];
    fs_err_t err = FS_INVAL;
    if (!path_resolve(j->dir, arg, path, PATH_LEN))
        files_say(sh, true, j->who, ": ", arg, ": path too long", NULL);
    else if ((err = fs_open(&j->f, files_cred(sh), path, FS_O_READ)) != FS_OK)
        files_say(sh, true, j->who, ": ", arg, ": ", fs_strerror(err), NULL);
    if (err == FS_OK) {
        j->open = true;
        if (j->marks)
            shell_file_mark(sh, arg, j->n > 1);
        return;
    }
    shell_job_failed(sh);
    j->next++;
}

static void cat_close(shell_t *sh, cat_job_t *j) {
    fs_close(&j->f);
    j->open = false;
    if (j->marks)
        shell_file_mark(sh, NULL, j->n > 1);
    j->next++;
}

static bool cat_step(shell_t *sh, void *arg, bool cancel) {
    cat_job_t *j = arg;
    bool finished = cancel;
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; !finished && loop_step_more(t0, time_us_64(), STEP_US, round);
         round++) {
        if (!j->open) {
            if (j->next >= j->n) {
                if (j->marks)                       // the files' end (pipe.h)
                    shell_file_mark(sh, NULL, j->n > 1);
                finished = true;
                break;
            }
            cat_open_next(sh, j);
            if (!j->open)
                return true;                        // said why: one such message a step
            continue;
        }
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space < 64) {                           // wait for the client to read
            shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return true;
        }
        size_t n = space < (int)sizeof(j->buf) ? (size_t)space : sizeof(j->buf);
        size_t br;
        fs_err_t err = fs_read(&j->f, j->buf, n, &br);
        if (err != FS_OK) {
            const char *why = fs_strerror(err);
            if (j->n > 1)                           // which file, when there are several
                files_say(sh, true, "\n", j->who, ": ", j->names[j->next], ": ", why, NULL);
            else
                shell_eprintf(sh, "\n%s: %s\n", j->who, why);
            shell_job_failed(sh);
        }
        if (err == FS_OK && br > 0)
            shell_write(sh, j->buf, br);
        if (err != FS_OK || br == 0 || (j->marks && shell_file_skip(sh)))
            cat_close(sh, j);                       // error, end of file, or enough of it
    }
    if (!finished)
        return true;
    if (j->open)                                    // cancelled
        fs_close(&j->f);
    heap_release(HEAP_FILES, (void *)j->names);
    return job_done(j, j->hold);
}

// `cat`'s job over n names (copied here); `marks` as in cat_job_t.
static void cat_start(shell_t *sh, const char *who, int n, const char *const *names,
                      bool marks) {
    if (!sdcard_mount(sh))                  // says why, and fails the command
        return;
    // Small (744 B): stays in SRAM, not worth the pool (psram.md §5)
    cat_job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof(*j));
    char **copy = j ? files_copy_names(n, names) : NULL;
    if (!copy) {
        shell_eprintf(sh, "%s: out of memory\n", who);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->who = who;
    j->names = copy;
    j->n = n;
    j->marks = marks;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    job_start(sh, cat_step, j, &j->hold);
}

void files_cat(shell_t *sh, const char *who, const char *arg) {
    cat_start(sh, who, 1, &arg, false);
}

// --- cp ----------------------------------------------------------------------------------------

typedef struct {
    fs_file_t src, dst;
    char dst_path[PATH_LEN];
    char part_path[PATH_LEN + 8];   // <to>.part: written, then installed over <to> (#556)
    uint16_t src_mode;              // the source's mode: a new <to>'s, under the mask
    uint64_t done, size, t0;
    uint64_t synced_at;             // opened or last synced (files_sync_if_due())
    uint8_t buf[COPY_CHUNK];
    files_hold_t hold;          // the files hold (files.h), given back at the end
    char **names;               // the sources, then the destination word: copied
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    int n, next;                // sources names[0 .. n), the destination names[n]
    bool open;                  // copying names[next - 1] (src) to part_path (dst)
    // The files this job made (several sources), as hashes of their stored paths: two sources
    // with one name (`cp */config /backup`) mustn't have the second replace the first. A hash
    // collision would only refuse a copy.
    uint32_t made[CP_MADE_MAX];
    int n_made;
} cp_job_t;

// A path as the card names it (samepath_stored()), hashed (FNV-1a); 0 if it can't be.
static uint32_t stored_hash(const char *path) {
    char stored[PATH_LEN];
    if (!samepath_stored(path, stored, sizeof(stored)))
        return 0;
    uint32_t h = 2166136261u;
    for (const char *p = stored; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    return h ? h : 1;
}

static bool cp_made(const cp_job_t *j, uint32_t h) {
    for (int i = 0; h && i < j->n_made; i++)
        if (j->made[i] == h)
            return true;
    return false;
}

// Open the next source and its <to>.part, as the shell. False (said, the command failed) if it
// can't be.
static bool cp_open(shell_t *sh, cp_job_t *j, const char *a) {
    const fs_cred_t *who = files_cred(sh);
    const char *b = j->names[j->n];
    bool many = j->n > 1;
    char src[PATH_LEN];
    if (!path_resolve(j->dir, a, src, sizeof(src))) {
        files_say(sh, true, "cp: ", a, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    samepath_t same;
    samepath_stat_t ss;         // what the lookups found of src: no second lookup (#1011)
    if (!dest_for(sh, "cp", j->dir, src, b, many, j->dst_path, &same, &ss))
        return false;
    files_note_change(sh, j->dst_path);
    // The copy goes to <to>.part (part_name(): a name too long for it cut first) and replaces
    // <to> only once whole (files_install_part()): an abort or a full card leaves the old <to>
    // as it was (#556).
    if (!part_name(j->part_path, sizeof(j->part_path), j->dst_path)) {
        files_say(sh, true, "cp: ", a, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    files_note_change(sh, j->part_path);
    // (same: samepath_move(src, dst), from dest_for(): the same path, or the same inode.)
    if (same == SAMEPATH_SAME) {
        if (many)
            files_say(sh, true, "cp: ", a, ": source and destination are the same", NULL);
        else
            shell_eprintf(sh, "cp: source and destination are the same\n");
        shell_job_failed(sh);
        return false;
    }
    // A path too long to compare wasn't looked at in full: it is looked up by itself.
    bool dir = same == SAMEPATH_TOO_LONG ? kind_at(who, src) == FS_KIND_DIR
                                         : ss.found && ss.st.kind == FS_KIND_DIR;
    if (strcmp(src, "/") == 0 || dir) {
        files_say(sh, true, "cp: ", a, ": is a directory (cp copies files)", NULL);
        shell_job_failed(sh);
        return false;
    }
    fs_err_t err = fs_open(&j->src, who, src, FS_O_READ);
    if (err != FS_OK) {
        files_say(sh, true, "cp: ", a, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
        return false;
    }
    int kind = kind_at(who, j->dst_path);
    bool there = kind >= 0;
    if (kind == FS_KIND_DIR) {
        files_say(sh, true, "cp: ", many ? j->dst_path : b, ": is a directory", NULL);
        shell_job_failed(sh);
        fs_close(&j->src);
        return false;
    }
    if (there && many && cp_made(j, stored_hash(j->dst_path))) {
        files_say(sh, true, "cp: ", a, ": will not overwrite just-created ", j->dst_path, NULL);
        shell_job_failed(sh);
        fs_close(&j->src);
        return false;
    }
    // A new file only: a <to>.part already there is someone's, not ours to overwrite. Private
    // while it is written (permissions.md §5); its mode comes before the rename (cp_close()).
    err = fs_open(&j->dst, who, j->part_path,
                  FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    j->src_mode = ss.found ? ss.st.mode : FS_MODE_FILE;
    if (err != FS_OK) {
        if (err == FS_EXIST)
            files_part_exists(sh, "cp", path_basename(j->part_path));
        else
            files_say(sh, true, "cp: ", many ? j->dst_path : b, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
        fs_close(&j->src);
        return false;
    }
    j->done = 0;
    j->size = fs_size(&j->src);
    j->t0 = time_us_64();
    j->synced_at = j->t0;
    j->open = true;
    return true;
}

// The open copy ends: whole (err FS_OK, not cancelled or gone: installed over <to>), or not.
// The words for a failure are fs_strerror()'s (a short write's FS_NOSPC: "the card is full").
static void cp_close(shell_t *sh, cp_job_t *j, fs_err_t err, bool cancel, bool gone) {
    j->open = false;
    fs_close(&j->src);
    fs_err_t cr = fs_close(&j->dst);
    if (err == FS_OK)
        err = cr;
    const char *a = j->names[j->next - 1];
    bool many = j->n > 1;
    if (gone) {
        // The files are gone with the old mount, and the destination's name is another card's:
        // stop, deleting nothing (#446).
        shell_eprintf(sh, "cp: stopped after %llu of %llu bytes: " FILES_CARD_CHANGED "\n",
                     (unsigned long long)j->done, (unsigned long long)j->size);
        shell_job_failed(sh);
    } else if (cancel || err != FS_OK) {
        fs_remove(files_cred(sh), j->part_path);    // ours: the destination is untouched
        if (!cancel && many)
            files_say(sh, true, "cp: ", a, ": ", fs_strerror(err), NULL);
        else if (!cancel)
            shell_eprintf(sh, "cp: %s\n", fs_strerror(err));
        shell_eprintf(sh, "cp: stopped after %llu of %llu bytes; partial copy removed\n",
                     (unsigned long long)j->done, (unsigned long long)j->size);
        shell_job_failed(sh);
    } else {
        const char *why;
        // A new <to> gets the source's bits under the mask; a <to> that is there keeps its own
        // (cp onto a script leaves it marked to run).
        fs_take_mode(files_cred(sh), j->part_path, j->dst_path, j->src_mode);
        files_install_t r = files_install_part(sh, "cp", "copy", j->part_path, j->dst_path,
                                               true, &why);
        if (r != FILES_INSTALLED) {
            if (r == FILES_NOT_INSTALLED)
                fs_remove(files_cred(sh), j->part_path);
            files_say(sh, true, "cp: ", j->dst_path, ": ", why, NULL);
            shell_job_failed(sh);
            return;
        }
        uint64_t us = time_us_64() - j->t0;
        char line[96];
        snprintf(line, sizeof(line), "copied %llu bytes in %llu ms (%llu KB/s)",
                 (unsigned long long)j->done, (unsigned long long)(us / 1000),
                 (unsigned long long)(us ? j->done * 1000000 / 1024 / us : 0));
        if (many && j->n_made < CP_MADE_MAX)
            j->made[j->n_made++] = stored_hash(j->dst_path);
        if (many)
            files_say(sh, true, a, ": ", line, NULL);
        else
            files_say(sh, true, line, NULL);
    }
}

static bool cp_step(shell_t *sh, void *arg, bool cancel) {
    cp_job_t *j = arg;
    // A card pulled and put back since the start (#446): stop.
    bool gone = !cancel && files_card_changed(j->hold);
    uint64_t t0 = time_us_64();
    for (unsigned round = 0;
         !cancel && !gone && loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (!j->open) {
            if (j->next == j->n)
                break;
            if (!shell_job_room(sh, 3 * PATH_LEN))
                return true;                        // wait for the client to read
            cp_open(sh, j, j->names[j->next++]);
            continue;
        }
        size_t br, bw;
        fs_err_t err = fs_read(&j->src, j->buf, sizeof(j->buf), &br);
        if (err == FS_OK && br == 0) {
            cp_close(sh, j, FS_OK, false, false);   // whole: installed
            continue;
        }
        if (err == FS_OK)
            err = fs_write(&j->dst, j->buf, br, &bw);   // short: FS_NOSPC, the card full
        if (err != FS_OK) {
            cp_close(sh, j, err, false, false);
            continue;
        }
        j->done += br;
    }
    if (cancel || gone) {
        if (j->open) {
            cp_close(sh, j, FS_OK, cancel, gone);   // (it says so and fails the command)
        } else {
            if (gone)
                shell_eprintf(sh, "cp: stopped: " FILES_CARD_CHANGED "\n");
            shell_job_failed(sh);
        }
        not_reached(sh, "cp", cancel ? shell_stop_reason(sh) : FILES_CARD_CHANGED,
                    j->n - j->next, "source", "sources");
    } else if (j->open) {
        fs_err_t err = files_sync_if_due(&j->dst, &j->synced_at);
        if (err != FS_OK)
            cp_close(sh, j, err, false, false);     // the next step ends it, or opens the next
        else
            shell_job_ready(sh);                    // the copy goes on: no sleep (#1079)
        return true;
    } else if (j->next < j->n) {
        shell_job_ready(sh);                        // the next source is ready: no sleep (#1079)
        return true;
    }
    heap_release(HEAP_FILES, (void *)j->names);
    return job_done(j, j->hold);
}

static void cmd_cp(shell_t *sh, int argc, char **argv) {
    if (!path_args(sh, argc, argv, 2, argc - 1, "cp <from> <to>, cp <from>... <dir>") ||
        !sources_fit(sh, "cp", argc, argv))
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    cp_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    char **copy = j ? files_copy_names(argc - 1, (const char *const *)argv + 1) : NULL;
    if (!copy) {
        shell_eprintf(sh, "cp: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = copy;
    j->n = argc - 2;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    job_start(sh, cp_step, j, &j->hold);
}

// --- dispatch ----------------------------------------------------------------------------------

// --- Tab completion ------------------------------------------------------------------------------

// The SD card's lister for Tab (shell/complete.h). Only while the card is mounted: a Tab
// mustn't wait for a card to start up, nor log a failure each time there's none. At most
// TAB_DIR_MAX entries, about 20 sectors of a directory read with the main loop waiting.
complete_dir_t shell_list_dir(shell_t *sh, const char *dir, complete_entry_fn fn, void *arg) {
    char path[PATH_LEN];
    if (!sdcard_mounted() || !path_resolve(sh->cwd, dir, path, sizeof(path)))
        return COMPLETE_DIR_NONE;
    fs_dir_t d;
    if (fs_opendir(&d, files_cred(sh), path) != FS_OK)
        return COMPLETE_DIR_NONE;
    complete_dir_t r = COMPLETE_DIR_ALL;
    fs_stat_t st;
    for (unsigned n = 0;; n++) {
        if (fs_readdir(&d, &st) != FS_OK || !st.name[0])
            break;
        if (n == TAB_DIR_MAX) {
            r = COMPLETE_DIR_PART;
            break;
        }
        if (strcmp(st.name, ".") && strcmp(st.name, ".."))
            fn(st.name, st.kind == FS_KIND_DIR, arg);
    }
    fs_closedir(&d);
    return r;
}

// The path commands take their words (shell.h: runv), each path one word.
static void run_ls(shell_t *sh, int argc, char **argv) {
    // -l (also as a word of its own after another -l), then the paths; "--" ends the options.
    int i = 1;
    bool lng = false;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-l")) {
            shell_eprintf(sh, "usage: ls [-l] [path...]\n");
            shell_job_failed(sh);
            return;
        }
        lng = true;
    }
    argv += i - 1;
    argc -= i - 1;
    if (path_args(sh, argc, argv, 0, argc - 1, "ls [-l] [path...]"))
        cmd_ls(sh, argc - 1, (const char *const *)argv + 1, lng);
}

static void run_cd(shell_t *sh, int argc, char **argv) {
    if (path_args(sh, argc, argv, 0, 1, "cd [dir]"))
        cmd_cd(sh, argv[1]);
}

static void run_cat(shell_t *sh, int argc, char **argv) {
    if (path_args(sh, argc, argv, 1, argc - 1, "cat <file>..."))
        cat_start(sh, "cat", argc - 1, (const char *const *)argv + 1, false);
}

// `cat-files <filter> <file>...`: what fileform_rewrite() makes of a filter's file form
// (`grep x a b` runs as `cat-files grep a b | grep x`). cat over the files, its messages named
// for the filter, the file marks on (cat_job_t). Hidden: never offered, nothing to type.
static void run_cat_files(shell_t *sh, int argc, char **argv) {
    if (argc < 3) {
        shell_eprintf(sh, "usage: cat-files <filter> <file>...\n");
        shell_job_failed(sh);
        return;
    }
    cat_start(sh, argv[1], argc - 2, (const char *const *)argv + 2, true);
}

static void run_mkdir(shell_t *sh, int argc, char **argv) {
    if (!path_args(sh, argc, argv, 1, argc - 1, "mkdir <dir>..."))
        return;
    if (!sdcard_mount(sh))                  // says why, and fails the command
        return;
    mkdir_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    char **copy = j ? files_copy_names(argc - 1, (const char *const *)argv + 1) : NULL;
    if (!copy) {
        shell_eprintf(sh, "mkdir: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = copy;
    j->n = argc - 1;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    job_start(sh, mkdir_step, j, &j->hold);
}

static void run_pwd(shell_t *sh, char *args) { (void)args; shell_printf(sh, "%s\n", sh->cwd); }

const shell_cmd_t files_commands[] = {
    {"ls", NULL, run_ls, NULL, SHELL_PATH | SHELL_GLOB},
    {"cd", NULL, run_cd, NULL, SHELL_PATH | SHELL_GLOB | SHELL_DIR},
    {"pwd", run_pwd, NULL, NULL, 0},
    {"cat", NULL, run_cat, NULL, SHELL_PATH | SHELL_GLOB},
    {FILEFORM_CAT, NULL, run_cat_files, NULL, SHELL_HIDDEN},
    {"cp", NULL, cmd_cp, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
    {"mv", NULL, cmd_mv, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
    {"mkdir", NULL, run_mkdir, NULL, SHELL_PATH | SHELL_GLOB | SHELL_DIR},
    {0},
};

void files_help(shell_t *sh) {
    shell_printf(sh, "ls [-l] [path...] list directories (and files) on the SD card; -l modes\n");
    shell_printf(sh, "cd [dir], pwd     change / show the working directory\n");
    shell_printf(sh, "cat <file>...     print files, one after another (Ctrl-C stops)\n");
    shell_printf(sh, "cp <from> <to>    copy a file (Ctrl-C stops); cp <from>... <dir>\n");
    shell_printf(sh, "mv <from> <to>    move or rename; mv <from>... <dir>\n");
    shell_printf(sh, "rm [-r] <path>... delete files or empty directories; -r whole trees\n");
    shell_printf(sh, "mkdir <dir>...    create directories\n");
    shell_printf(sh, "chmod [-R] <mode> <path>...  change modes (the owner, root)\n");
    shell_printf(sh, "chown [-R] <user>[:<group>] <path>...  change owners (root)\n");
    shell_printf(sh, "du [-s] [path]    sizes of directory trees: bytes, space on the card\n");
    shell_printf(sh, "echo <text>       print the text (> file, >> file: into a file)\n");
    shell_printf(sh, "sh <file>         run a file of command lines (stops at a failed one)\n");
    shell_printf(sh, "sha256sum <file>  print a file's SHA-256 (also sha1sum, sha512sum)\n");
    shell_printf(sh, "sha256sum -c <list> check files against a list of checksums\n");
}
