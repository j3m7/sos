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
#include "core/wdog.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/rm.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "fs/fs.h"
#include "shell/options.h"
#include "shell/complete.h"
#include "shell/fileform.h"

#define PATH_LEN     256        // a path of up to 255 bytes, and its NUL
#define STEP_US      20000      // work per job step before letting the main loop run
#define COPY_CHUNK   4096
#define CP_MADE_MORE 256        // the files made are kept for so many more at a time: a line's words (GLOB_WORDS_MAX)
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
    if (!strncmp(line, "sudo ", 5))                  // the command is what follows it
        line += 5 + strspn(line + 5, " ");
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
// Only core 0 asks and changes them (the shells, SFTP, cron, `user del`, and script_host.c for core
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
    return sh && sh->io ? files_cred_of(shell_uid(sh)) : &FS_USER;
}

void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap) {
    snprintf(out, cap, "/");
    bool root = shell_user_is_root(uid);
    if (uid == SHELL_UID_NOBODY || (!root && (!name || !name[0])))
        return;
    // Root passes on a card that isn't adopted, but /root there is another configuration's.
    if (root && fs_card_not_adopted())
        return;
    const fs_cred_t *who = files_cred_own(uid);
    char home[48];
    if (root)
        snprintf(home, sizeof(home), "%s", CARD_ROOT_HOME);
    else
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

const char *shell_home(shell_t *sh, uint16_t uid, const char *user, bool mount, char *out,
                       size_t cap) {
    if (!sdcard_mounted()) {
        if (!mount)
            return "~: the card isn't mounted";
        if (!sdcard_mount(sh))
            return "";                          // said why
    }
    files_home_dir(uid, user, out, cap);
    return strcmp(out, "/") ? NULL : "~: you have no home directory";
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
static bool resolve(shell_t *sh, const char *cmd, const char *arg, char *out) {
    if (!path_resolve(sh->cwd, arg ? arg : "", out, PATH_LEN)) {
        shell_eprintf(sh, "path too long\n");
        shell_job_failed(sh);
        return false;
    }
    if (!sdcard_mount(sh))
        return false;                       // (it said why, and failed the command)
    fs_err_t err = asdir_dots(files_cred(sh), sh->cwd, arg ? arg : "");
    if (err != FS_OK) {
        files_say(sh, true, cmd, arg, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
    }
    return err == FS_OK;
}

// What is at `path`, looked up as `who`: its kind (fs_kind_t), or minus the lookup's error (no
// such name, or any other reason). Not inlined: the
// fs_stat_t (296 bytes) is this frame's alone, not its callers', which go on to deeper calls.
static __attribute__((noinline)) int kind_at(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    return err == FS_OK ? st.kind : -(int)err;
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
        shell_job_misused(sh);
    }
    return ok;
}

void files_bad_option(shell_t *sh, const char *cmd, const char *why, const char *usage) {
    shell_eprintf(sh, "%s: %s\nusage: %s\n", cmd, why, usage);
    shell_job_misused(sh);
}

// The options of `known`, none with a value: each one's place in it as a bit of *given, the last one in
// *last. The paths then start at (*argv)[1] again. False: said why not.
static bool path_options(shell_t *sh, int *argc, char ***argv, const char *known, unsigned *given,
                         int *last, const char *usage) {
    options_t o;
    options_begin(&o, *argc, *argv, known);
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            files_bad_option(sh, (*argv)[0], o.why, usage);
            return false;
        }
        *given |= 1u << (strchr(known, c) - known);
        *last = c;
    }
    *argc -= o.at - 1;
    *argv += o.at - 1;
    return true;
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

// Before the card call of files_install_part(). The host tests that link no wdog.c feed nothing.
#pragma weak wdog_feed
static void call_ahead(void) {
    if (wdog_feed)
        wdog_feed();
}

// "No such name" from the layer: the name, or a directory on the way to it.
static bool no_name(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// What is at `dest` after a failed install: its kind (fs_kind_t), DEST_NONE when the layer says
// there is no such name, DEST_UNKNOWN when the look failed. A frame of its own for the fs_stat_t,
// as kind_at().
enum { DEST_NONE = -1, DEST_UNKNOWN = -2 };
static __attribute__((noinline)) int dest_at(const fs_cred_t *who, const char *dest) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, dest, &st);
    return err == FS_OK ? (int)st.kind : no_name(err) ? DEST_NONE : DEST_UNKNOWN;
}

fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made) {
    fs_err_t err = fs_open(f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err == FS_OK && (err = fs_file_id(f, made)) != FS_OK) {
        fs_close(f);
        fs_remove(who, path);               // the same pass: the file just made
    }
    return err;
}

// What `path` is now against `made`. A frame of its own for the fs_stat_t, as kind_at().
enum { MADE_SAME, MADE_GONE, MADE_OTHER, MADE_UNKNOWN };
static __attribute__((noinline)) int made_at(const fs_cred_t *who, const char *path,
                                             const fs_id_t *made, fs_err_t *err) {
    fs_stat_t st;
    *err = fs_stat(who, path, &st);
    if (*err != FS_OK)
        return no_name(*err) ? MADE_GONE : MADE_UNKNOWN;
    return st.kind == FS_KIND_FILE && st.id.ino == made->ino && st.id.gen == made->gen
               ? MADE_SAME : MADE_OTHER;
}

const char *files_not_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_err_t err;
    int at = made_at(who, path, made, &err);
    return at == MADE_SAME    ? NULL
           : at == MADE_GONE  ? "the temporary file is gone"
           : at == MADE_OTHER ? "another file is in the temporary file's place"
                              : fs_strerror(err);
}

bool files_remove_made(shell_t *sh, const char *cmd, const fs_cred_t *who, const char *path,
                       const fs_id_t *made) {
    fs_err_t err;
    int at = made_at(who, path, made, &err);
    if (at == MADE_SAME) {
        err = fs_remove(who, path);
        if (err == FS_OK || no_name(err))
            return true;
    }
    if (at == MADE_GONE)
        files_say(sh, true, cmd, ": ", path, ": the temporary file is gone", NULL);
    else
        files_say(sh, true, cmd, ": ", path, " is left: ",
                  at == MADE_OTHER ? "another file is in the temporary file's place"
                                   : fs_strerror(err), NULL);
    return false;
}

// files_install_part_as()'s step before the rename: `part` is private until here. The owner
// first, then the mode, as fs_take_mode().
static fs_err_t take_perm(const fs_cred_t *who, const char *part, const files_perm_t *from) {
    unsigned mode = from->mode & 0777u & ~FS_UMASK;
    if (fs_cred_is_root(who)) {
        if (from->uid || from->gid) {
            fs_err_t err = fs_set_owner(who, part, from->uid, from->gid);
            if (err != FS_OK)
                return err;
        }
    } else if (from->gid != who->gid) {
        mode = (mode & ~0070u) | (mode & (mode << 3) & 0070u);
    }
    return mode == FS_MODE_FILE_PRIVATE ? FS_OK : fs_set_mode(who, part, mode);
}

// One rename puts the .part in place. With `replace` it is a replacing one (FS_RENAME_REPLACE): a
// file at `dest` gives way in the same change to the card, so the name has the old file or the
// new one whenever the power goes, and no other name is used on the way. Without it the rename
// refuses a name that is there.
// First the .part takes what it keeps of the file at `dest` (fs_take_mode(): its mode, and for
// root its owner and group; `fresh` for a new name). The rename is made only when that was read
// and given: a failure there is a failure of the install, handled as the rename's.
// After a failure, one look at `dest` decides what becomes of the .part:
// - a directory is there: "is a directory", and the caller deletes the .part, with or without
//   `replace` (in a sticky directory the rename says "permission denied" for someone's
//   directory before it says what it is);
// - without `replace`: the caller deletes it;
// - with `replace` and an old file there, which is as it was: the .part stays, whatever the
//   failure (the file is open, isn't the caller's to replace in a sticky directory, the card is
//   full or failed): a long download isn't thrown away. Why, and where the new file is, are
//   printed (FILES_KEPT). A look that fails counts as a file there. The .part is private
//   still, or has the mode and owner it was to take already;
// - with `replace` and nothing there: the caller deletes it.
// The words are fs_strerror()'s.
// The rename walks to both names, a second or two on a slow card a hundred directories down, so
// the watchdog is fed before it (after the mode was taken, which is card calls too), and after
// it for what the caller does next.
// `from` NULL: what `part` takes is the file at `dest`'s, or `fresh`.
static files_install_t install_part(shell_t *sh, const char *cmd, const char *what,
                                    const char *part, const fs_id_t *made, const char *dest,
                                    bool replace,
                                    unsigned fresh, const files_perm_t *from, const char **why) {
    const fs_cred_t *who = files_cred(sh);
    call_ahead();
    // `part` is changed and renamed only while it is the file `made`.
    // A look that fails, the .part gone among them, is answered as the rename's failure.
    fs_err_t err;
    if (made_at(who, part, made, &err) == MADE_OTHER) {
        *why = files_not_made(who, part, made);
        return FILES_NOT_INSTALLED;
    }
    call_ahead();               // each look is a walk of the path
    if (err == FS_OK)
        err = from ? take_perm(who, part, from) : fs_take_mode(who, part, dest, fresh);
    if (err == FS_OK) {
        call_ahead();
        err = fs_rename(who, part, dest, replace ? FS_RENAME_REPLACE : 0);
    }
    call_ahead();
    if (err == FS_OK) {
        *why = NULL;
        return FILES_INSTALLED;
    }
    int at = dest_at(who, dest);
    *why = at == FS_KIND_DIR             ? fs_strerror(FS_ISDIR)
           : err == FS_EXIST && !replace ? "exists (-f replaces it)"
                                         : fs_strerror(err);
    // The .part itself gone (no such name, with one at `dest`): there is nothing to keep.
    if (!replace || at == FS_KIND_DIR || at == DEST_NONE || no_name(err))
        return FILES_NOT_INSTALLED;
    files_say(sh, true, cmd, ": ", dest, ": ", *why, NULL);
    files_say(sh, true, cmd, ": the ", what, " is in ", part, NULL);
    *why = "not replaced";
    return FILES_KEPT;
}

files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what,
                                   const char *part, const fs_id_t *made, const char *dest,
                                   bool replace, unsigned fresh, const char **why) {
    return install_part(sh, cmd, what, part, made, dest, replace, fresh, NULL, why);
}

files_install_t files_install_part_as(shell_t *sh, const char *cmd, const char *what,
                                      const char *part, const fs_id_t *made, const char *dest,
                                      bool replace, const files_perm_t *from, const char **why) {
    return install_part(sh, cmd, what, part, made, dest, replace, 0, from, why);
}

// --- users and groups by name (without modes.c) ---------------------------------------------------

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

// --- cd / pwd / mkdir / mv / echo ---------------------------------------------------------

static void cmd_cd(shell_t *sh, const char *arg) {
    // A command always has its shell. Said for clang's analyzer: files_cred() below accepts no
    // shell (SFTP, Lua), and without this it takes that test as a sign sh may be NULL here.
    assert(sh);
    char path[PATH_LEN];
    char home[SHELL_PATH_MAX];
    if (!arg)                           // `cd` alone: the user's home ("/" with none, or no card)
        files_home_dir(shell_uid(sh), shell_user(sh), home, sizeof(home));
    if (!resolve(sh, "cd: ", arg ? arg : home, path))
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

// mkdir [-p] <dir>...: a job, MKDIR_STEP directories a step (with -p, so many parts of a path). One fs_mkdir() in a large directory is a
// scan, a cluster taken and that cluster cleared: a line of 256 of them (globbing, #987) mustn't
// hold the main loop past the watchdog. A directory that can't be made is reported and the rest
// still made; the command then fails, as POSIX mkdir does. Ctrl-C stops between directories.
#define MKDIR_STEP 4

typedef struct {
    char **names;               // as typed, copied (files_copy_names(), globbing.md §4.6)
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    int n, next;
    bool parents;               // -p
    size_t made;                // ... names[next] is there up to this byte, as typed
    files_hold_t hold;          // the files hold (files.h), given back at the end
} mkdir_job_t;

static void mkdir_one(shell_t *sh, const char *dir, const char *arg) {
    char path[PATH_LEN];
    if (!path_resolve(dir, arg, path, sizeof(path))) {
        files_say(sh, true, "mkdir: ", arg, ": path too long", NULL);
        shell_job_failed(sh);
        return;
    }
    // "x/." and "x/.." are never a new name.
    fs_err_t err = asdir_dots(files_cred(sh), dir, arg);
    if (err != FS_OK) {
    } else if (path_ends_in_dots(arg)) {
        err = kind_at(files_cred(sh), path) >= 0 || !strcmp(path, "/") ? FS_EXIST : FS_NOENT;
    } else {
        files_note_change(sh, path);
        err = fs_mkdir(files_cred(sh), path);
    }
    if (err != FS_OK) {
        files_say(sh, true, "mkdir: ", arg, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
    }
}

// -p: the next part of names[next] that isn't there, going by the path as typed: "a/q/../c" makes a/q
// too, as on Linux. True when the path is done, or can't be made.
static bool mkdir_parents(shell_t *sh, mkdir_job_t *j) {
    const char *arg = j->names[j->next], *why = "path too long";
    const fs_cred_t *who = files_cred(sh);
    char path[PATH_LEN];
    if (!j->made && path_resolve(j->dir, arg, path, sizeof(path)) && is_dir(who, path) &&
        asdir_dots(who, j->dir, arg) == FS_OK)
        return true;
    size_t from = j->made + strspn(arg + j->made, "/"), end = from + strcspn(arg + from, "/");
    if (path_resolve_n(j->dir, arg, end, path, sizeof(path))) {
        bool last = !arg[end + strspn(arg + end, "/")];
        // What stands left of a "." or ".." is there by now, but may not let the user through.
        bool dots = !strncmp(arg + from, "..", end - from) && end - from <= 2;
        int kind = dots ? FS_KIND_DIR : kind_at(who, path);
        fs_err_t err = dots && from          ? asdir_passes(who, j->dir, arg, from)
                       : kind == FS_KIND_DIR ? FS_OK
                       : kind < 0            ? FS_NOENT
                       : last                ? FS_EXIST
                                             : FS_NOTDIR;
        if (kind < 0) {
            files_note_change(sh, path);
            err = fs_mkdir(who, path);
            if (err == FS_EXIST && is_dir(who, path))
                err = FS_OK;                // another session was faster
        }
        if (err == FS_OK) {
            j->made = last ? 0 : end;
            return last;
        }
        why = fs_strerror(err);
    }
    files_say(sh, true, "mkdir: ", arg, ": ", why, NULL);
    shell_job_failed(sh);
    j->made = 0;
    return true;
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
        if (!j->parents)
            mkdir_one(sh, j->dir, j->names[j->next++]);
        else if (mkdir_parents(sh, j))
            j->next++;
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
    const fs_cred_t *who = files_cred(sh);
    fs_err_t walk = asdir_dots(who, cwd, to);
    if (walk != FS_OK) {
        files_say(sh, true, cmd, ": ", to, ": ", fs_strerror(walk), NULL);
        shell_job_failed(sh);
        return false;
    }
    if (!many) {
        // `cp f x/`: x must be a directory. Only a directory that moves may be named so while x
        // is still missing (`mv d new/`). A source that is missing is the call's to report.
        if (path_names_dir(to) && !is_dir(who, dst)) {
            int from = kind_at(who, src), at = kind_at(who, dst);
            // Any other failed lookup (permission) is the call's to report too.
            bool missing = at == -(int)FS_NOENT || at == -(int)FS_NOPATH || at == -(int)FS_NOTDIR;
            if (from >= 0 && (at >= 0 || (missing && (from != FS_KIND_DIR || path_ends_in_dots(to))))) {
                // As GNU: "Not a directory", but "No such file" for a missing "x/.".
                files_say(sh, true, cmd, ": ", to, ": ",
                          fs_strerror(at < 0 && path_ends_in_dots(to) ? FS_NOENT : FS_NOTDIR), NULL);
                shell_job_failed(sh);
                return false;
            }
        }
        return into_dir(sh, src, dst, same, ss);
    }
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
    fs_err_t walk = asdir_dots(files_cred(sh), sh->cwd, to);
    if (walk != FS_OK) {
        files_say(sh, true, cmd, ": ", to, ": ", fs_strerror(walk), NULL);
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
    bool keep;                  // -n: nothing that is there is replaced
    uint32_t moved[8];          // the sources that moved, a bit each
} mv_job_t;

#define MV_MARKS 256            // sources moved[] has a bit for

// Whether a source before names[k] that moved, or may have, has `src`'s name: moved into the same
// directory, what it put there would be replaced, and be nowhere.
static __attribute__((noinline)) bool mv_name_taken(const mv_job_t *j, int k, const char *src) {
    char other[PATH_LEN];
    for (int i = 0; i < k; i++)
        if ((i >= MV_MARKS || (j->moved[i / 32] >> (i % 32) & 1u)) &&
            path_resolve(j->dir, j->names[i], other, sizeof(other)) &&
            !strcmp(path_basename(other), path_basename(src)))
            return true;
    return false;
}

// Source `k` of the job; true if it moved.
static bool mv_one(shell_t *sh, mv_job_t *j, int k) {
    const char *cwd = j->dir, *a = j->names[k], *b = j->names[j->n];
    bool many = j->n > 1, keep = j->keep;
    char src[PATH_LEN], dst[PATH_LEN];
    if (!path_resolve(cwd, a, src, sizeof(src))) {
        files_say(sh, true, "mv: ", a, ": path too long", NULL);
        shell_job_failed(sh);
        return false;
    }
    // Nothing is moved by the name "." or "..": `mv d/typo/.. x` would move d.
    fs_err_t as_typed = path_ends_in_dots(a) ? FS_INVAL : asdir_check(files_cred(sh), cwd, a, src);
    if (as_typed != FS_OK) {
        files_say(sh, true, "mv: ", a, ": ",
                  as_typed == FS_INVAL ? "'.' and '..' can't be moved" : fs_strerror(as_typed),
                  NULL);
        shell_job_failed(sh);
        return false;
    }
    samepath_t same;
    samepath_stat_t ss;         // what the lookups found of src: no second lookup (#1011)
    if (!dest_for(sh, "mv", cwd, src, b, many, dst, &same, &ss))
        return false;
    if (many && mv_name_taken(j, k, src)) {
        // As GNU mv: "will not overwrite just-created".
        files_say(sh, true, "mv: ", a, ": not moved over ", dst, ", moved there just now", NULL);
        shell_job_failed(sh);
        return false;
    }
    // -n: a name that is taken is left, and that is no failure (as GNU mv). A missing source
    // still is one, and so is a directory into itself.
    if (keep && ss.found &&
        (same == SAMEPATH_APART || (same == SAMEPATH_SAME && ss.st.kind != FS_KIND_DIR)) &&
        kind_at(files_cred(sh), dst) >= 0)
        return false;
    files_note_change(sh, src);
    files_note_change(sh, dst);
    // A directory moved into itself would be lost (FatFs did so, #492; the layer refuses it as
    // FS_INVAL): `mv * d` with d among the sources, or d/sub into d/sub/x, is refused for that
    // source, in mv's own words.
    const char *refused = samepath_refusal(same);
    if (refused) {
        files_say(sh, true, "mv: ", a, ": ", refused, NULL);
        shell_job_failed(sh);
        return false;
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
        return false;
    }
    // A file at dst is replaced by the one rename, so that a cut or a failure leaves the old file
    // or the new one there. Nothing is asked, also for a file without write permission: it is the
    // directory's permission that counts (GNU mv asks then, only at a terminal). With -n the
    // rename itself refuses a name taken since the look above.
    fs_err_t err = fs_rename(files_cred(sh), src, dst, keep ? 0 : FS_RENAME_REPLACE);
    if (keep && err == FS_EXIST)
        return false;
    if (err != FS_OK) {
        // Both sides: a missing source and a taken destination fail here alike; dst is
        // resolved, so a move into a directory shows the name it would have taken.
        // FS_EXIST: a directory onto a directory, empty or not: the layer replaces files only.
        files_say(sh, true, "mv: ", a, " to ", dst, ": ",
                  err == FS_EXIST ? "a directory is there, and mv replaces none" : fs_strerror(err),
                  NULL);
        shell_job_failed(sh);
    }
    return err == FS_OK;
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
        int at = j->next++;
        if (mv_one(sh, j, at) && at < MV_MARKS)
            j->moved[at / 32] |= 1u << (at % 32);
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
    static const char usage[] = "mv [-fn] <from> <to>, mv [-fn] <from>... <dir>";
    unsigned given = 0;
    int last = 0;                           // of -f and -n the last one counts, as GNU mv's
    if (!path_options(sh, &argc, &argv, "fn", &given, &last, usage) ||
        !path_args(sh, argc, argv, 2, argc - 1, usage) ||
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
    j->keep = last == 'n';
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
    if (!resolve(sh, "", name, abs))
        return false;
    // `> x/` makes and writes no file, whatever is at x (Linux: "Is a directory").
    if (path_names_dir(name)) {
        files_say(sh, true, name, ": ", fs_strerror(FS_ISDIR), NULL);
        shell_job_failed(sh);
        return false;
    }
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
//
// The card is read a block at a time, whatever room the output has: lwext4 reads a piece of a
// block a sector at a time (docs/design/ext4.md §9.5), and many outputs offer 1 KB at a time
// (shell_write_space()). What was read goes out in pieces of the room there is.
#define CAT_CHUNK 4096
#define CAT_SMALL 512
typedef struct {
    fs_file_t f;
    bool open;                  // f is a file of names[], names[next]
    bool in;                    // ... or that is "-", what is piped in, and there is no f
    bool marks;                 // a file form's: shell_file_mark() around each file
    int next, n;                // names[next] is the file printed or opened next, of n
    const char *who;            // the command named in messages (cat, or the file form's filter)
    char **names;               // as typed, copied (files_copy_names())
    char dir[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    char *buf;                  // what is read into: CAT_CHUNK bytes, or `small` with no room
    size_t cap;                 // its size
    size_t off, len;            // read and not yet written: buf[off .. len)
    char small[CAT_SMALL];
    files_hold_t hold;          // the files hold (files.h), given back at the end
} cat_job_t;

// Open names[next], or say why not and go past it. One name a call: a run of names that can't
// be opened takes a step each (cat_step()), not a burst of messages in one.
static void cat_open_next(shell_t *sh, cat_job_t *j) {
    const char *arg = j->names[j->next];
    if (!j->marks && !strcmp(arg, "-")) {
        j->open = j->in = shell_input_piped(sh);
        if (j->open)
            return;
        shell_eprintf(sh, "cat: -: nothing is piped in\n");
        shell_job_failed(sh);
        j->next++;
        return;
    }
    char path[PATH_LEN];
    fs_err_t err = FS_INVAL;
    if (!path_resolve(j->dir, arg, path, PATH_LEN))
        files_say(sh, true, j->who, ": ", arg, ": path too long", NULL);
    else if ((err = asdir_check(files_cred(sh), j->dir, arg, path)) != FS_OK ||
             (err = fs_open(&j->f, files_cred(sh), path, FS_O_READ)) != FS_OK)
        files_say(sh, true, j->who, ": ", arg, ": ", fs_strerror(err), NULL);
    if (err == FS_OK) {
        j->open = true;
        if (j->marks)
            shell_file_mark(sh, arg, j->n > 1);
        return;
    }
    shell_job_failed_whole(sh);         // the other files are written
    j->next++;
}

static void cat_close(shell_t *sh, cat_job_t *j) {
    if (!j->in)
        fs_close(&j->f);
    j->open = j->in = false;
    j->off = j->len = 0;        // what a stage that has enough of the file left unwritten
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
        fs_err_t err = FS_OK;
        if (j->off == j->len) {
            j->off = j->len = 0;
            size_t br = 0;
            if (j->in) {
                int got = shell_read_in(sh, j->buf, j->cap);
                if (!got)
                    return true;                    // none yet: the next pass
                if (got == SHELL_IN_FAILED)
                    shell_job_failed(sh);           // cut: the command before said why
                br = got > 0 ? (size_t)got : 0;
            } else {
                err = fs_read(&j->f, j->buf, j->cap, &br);
            }
            if (err == FS_OK)
                j->len = br;
        }
        if (err != FS_OK) {
            const char *why = fs_strerror(err);
            if (j->n > 1)                           // which file, when there are several
                files_say(sh, true, "\n", j->who, ": ", j->names[j->next], ": ", why, NULL);
            else
                shell_eprintf(sh, "\n%s: %s\n", j->who, why);
            shell_job_failed(sh);
        }
        size_t left = j->len - j->off, n = left < (size_t)space ? left : (size_t)space;
        if (n)
            shell_write(sh, j->buf + j->off, n);
        j->off += n;
        if (err != FS_OK || n == 0 || (j->marks && shell_file_skip(sh)))
            cat_close(sh, j);                       // error, end of file, or enough of it
    }
    if (!finished)
        return true;
    if (j->open && !j->in)                          // cancelled
        fs_close(&j->f);
    heap_release(HEAP_FILES, (void *)j->names);
    if (j->buf != j->small)
        heap_release(HEAP_FILES, j->buf);
    return job_done(j, j->hold);
}

// `cat`'s job over n names (copied here); `marks` as in cat_job_t.
static void cat_start(shell_t *sh, const char *who, int n, const char *const *names,
                      bool marks) {
    bool card = marks;
    for (int i = 0; i < n; i++)
        card |= strcmp(names[i], "-") != 0;
    if (card && !sdcard_mount(sh))          // says why, and fails the command
        return;
    // Small (under 1 KB): stays in SRAM, not worth the pool (psram.md §5)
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
    // The block, in SRAM on every board, only from room above the reserve: short of memory, `cat`
    // is slower, not refused.
    j->buf = heap_alloc_reserved(HEAP_FILES, CAT_CHUNK);
    j->cap = CAT_CHUNK;
    if (!j->buf) {
        j->buf = j->small;
        j->cap = sizeof(j->small);
    }
    job_start(sh, cat_step, j, &j->hold);
}

void files_cat(shell_t *sh, const char *who, const char *arg) {
    cat_start(sh, who, 1, &arg, false);
}

// --- cp ----------------------------------------------------------------------------------------

#define CP_ROOM (WALK_PATH_LEN + PATH_LEN + 128)    // an entry's messages at most: its path, a name, why
_Static_assert(CP_ROOM <= SHELL_ROOM_MAX, "an output offers that much when it is empty");
#define CP_MADE_DIR 0x8000u     // in cp_tree_t.mode: the directory is one this cp made

// -r: the directory being copied. Its paths on the card are the walk's (up to 511 bytes), a copy's are dst_path
// (up to 255, as typed ones).
typedef struct {
    walk_t walk;
    bool on;                    // copying names[next - 1], a directory
    bool all;                   // so far everything in it was copied
    size_t src_top, dst_top;    // where the way down begins in the walk's path, and ends in dst_path
    fs_id_t dst_id;             // the directory it is copied to, once there: never copied itself
    bool dst_there;
    uint16_t mode[WALK_LEVELS]; // of the directories being walked
    unsigned files, dirs;       // copied
    uint64_t bytes, t0;
} cp_tree_t;

typedef struct {
    fs_file_t src, dst;
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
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
    bool open;                  // copying a file (src) to part_path (dst): names[next - 1], or one below it
    cp_tree_t *tree;            // -r: else NULL
    // The files this job made (several sources), as hashes of their stored paths: two sources
    // with one name (`cp */config /backup`) mustn't have the second replace the first. A hash
    // collision would only refuse a copy.
    uint32_t *made;
    int n_made, made_cap;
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

// Room for one more in `made`, before its file is copied: without it nothing would keep a later source from
// replacing that. More than a line's words (-r) leave the heap its reserve.
static bool cp_made_room(cp_job_t *j) {
    if (j->n == 1 || j->n_made < j->made_cap)
        return true;
    const size_t n = ((size_t)j->made_cap + CP_MADE_MORE) * sizeof(*j->made);
    uint32_t *more = j->made ? heap_realloc_reserved(HEAP_FILES, j->made, n) : fs_files_alloc(HEAP_FILES, n);
    if (!more)
        return false;
    j->made = more;
    j->made_cap += CP_MADE_MORE;
    return true;
}

// Messages name the file they are about: there is more than one.
static bool cp_named(const cp_job_t *j) {
    return j->n > 1 || (j->tree && j->tree->on);
}

static bool cp_refuse(shell_t *sh, const char *path, const char *why) {
    files_say(sh, true, "cp: ", path, ": ", why, NULL);
    shell_job_failed(sh);
    return false;
}

static void cp_tree_end(shell_t *sh, cp_job_t *j, const char *why);

// With -r, what every later file would meet too (a full card, no memory) ends it all.
static void cp_stop(shell_t *sh, cp_job_t *j, const char *why) {
    if (!j->tree)
        return;
    if (j->tree->on)
        cp_tree_end(sh, j, why);
    not_reached(sh, "cp", why, j->n - j->next, "source", "sources");
    j->next = j->n;
}

// Open the file `src`, called `a` in messages, and dst_path's .part, as the shell. False (said, the command
// failed) if it can't be.
static bool cp_file(shell_t *sh, cp_job_t *j, const char *a, const char *src, uint16_t mode) {
    const fs_cred_t *who = files_cred(sh);
    const char *to = cp_named(j) ? j->dst_path : j->names[j->n];
    files_note_change(sh, j->dst_path);
    // The copy goes to <to>.part (part_name(): a name too long for it cut first) and replaces
    // <to> only once whole (files_install_part()): an abort or a full card leaves the old <to>
    // as it was (#556).
    if (!part_name(j->part_path, sizeof(j->part_path), j->dst_path))
        return cp_refuse(sh, a, "path too long");
    files_note_change(sh, j->part_path);
    fs_err_t err = fs_open(&j->src, who, src, FS_O_READ);
    if (err != FS_OK)
        return cp_refuse(sh, a, fs_strerror(err));
    int kind = kind_at(who, j->dst_path);
    bool there = kind >= 0;
    if (kind == FS_KIND_DIR) {
        fs_close(&j->src);
        return cp_refuse(sh, to, "is a directory");
    }
    if (there && j->n > 1 && cp_made(j, stored_hash(j->dst_path))) {
        files_say(sh, true, "cp: ", a, ": will not overwrite just-created ", j->dst_path, NULL);
        shell_job_failed(sh);
        fs_close(&j->src);
        return false;
    }
    if (!cp_made_room(j)) {
        fs_close(&j->src);
        cp_refuse(sh, a, "out of memory");
        cp_stop(sh, j, "out of memory");
        return false;
    }
    // A new file only: a <to>.part already there is someone's, not ours to overwrite. Private
    // while it is written (permissions.md §5); its mode comes before the rename (cp_close()).
    err = files_open_new(&j->dst, who, j->part_path, &j->part_id);
    j->src_mode = mode;
    if (err != FS_OK) {
        if (err == FS_EXIST)
            files_part_exists(sh, "cp", cp_named(j) ? j->part_path : path_basename(j->part_path));
        else
            files_say(sh, true, "cp: ", to, ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
        fs_close(&j->src);
        if (err == FS_NOSPC)
            cp_stop(sh, j, fs_strerror(err));
        return false;
    }
    j->done = 0;
    j->size = fs_size(&j->src);
    j->t0 = time_us_64();
    j->synced_at = j->t0;
    j->open = true;
    return true;
}

// dest_for() for `cp -r d/. to`, what is in d: into `to` itself, whether it is there or not (as GNU's cp, for
// "d/.." too).
static bool dest_of_dots(shell_t *sh, cp_job_t *j, const char *src, samepath_t *same, samepath_stat_t *ss) {
    const char *to = j->names[j->n];
    if (!path_resolve(j->dir, to, j->dst_path, PATH_LEN))
        return cp_refuse(sh, to, "path too long");
    fs_err_t err = asdir_check(files_cred(sh), j->dir, to, j->dst_path);
    if (err != FS_OK)
        return cp_refuse(sh, to, fs_strerror(err));
    *same = samepath_move_stat(files_cred(sh), src, j->dst_path, ss, NULL);
    return true;
}

// --- cp -r: a directory ---

static void cp_tree_start(cp_job_t *j, const fs_cred_t *who, const char *src) {
    cp_tree_t *t = j->tree;
    memset(t, 0, sizeof(*t));
    t->on = t->all = true;
    t->src_top = strlen(src) + (src[1] != '\0');
    t->dst_top = strcmp(j->dst_path, "/") ? strlen(j->dst_path) : 0;
    t->t0 = time_us_64();
    walk_start(&t->walk, who, src);             // (it fits: a typed path)
}

// dst_path for the entry the walk just gave. False: too long.
static bool cp_tree_dst(cp_job_t *j) {
    const cp_tree_t *t = j->tree;
    const char *path = walk_path(&t->walk), *down = strlen(path) > t->src_top ? path + t->src_top : "";
    size_t room = PATH_LEN - t->dst_top;
    return (size_t)snprintf(j->dst_path + t->dst_top, room, "%s%s", *down || !t->dst_top ? "/" : "", down) < room;
}

static void cp_tree_refuse(shell_t *sh, cp_job_t *j, const char *path, const char *why) {
    cp_refuse(sh, path, why);
    j->tree->all = false;
}

// The directory's walk is over: what was copied. `why`: it was stopped.
static void cp_tree_end(shell_t *sh, cp_job_t *j, const char *why) {
    cp_tree_t *t = j->tree;
    walk_stop(&t->walk);
    t->on = false;
    uint64_t us = time_us_64() - t->t0;
    char line[160];
    snprintf(line, sizeof(line), "copied %u %s and %u %s, %llu bytes in %llu ms (%llu KB/s)%s",
             t->files, t->files == 1 ? "file" : "files", t->dirs, t->dirs == 1 ? "directory" : "directories",
             (unsigned long long)t->bytes, (unsigned long long)(us / 1000),
             (unsigned long long)(us ? t->bytes * 1000000 / 1024 / us : 0),
             why || !t->all ? "; not all of it" : "");
    if (why)
        files_say(sh, true, "cp: ", j->names[j->next - 1], ": stopped (", why, "): ", line, NULL);
    else
        files_say(sh, true, j->names[j->next - 1], ": ", line, NULL);
}

// A directory of the tree: made, or there already.
static void cp_tree_dir(shell_t *sh, cp_job_t *j, const fs_stat_t *st) {
    cp_tree_t *t = j->tree;
    const fs_cred_t *who = files_cred(sh);
    const char *src = walk_path(&t->walk);
    if (!cp_tree_dst(j)) {
        cp_tree_refuse(sh, j, src, "path too long");
        walk_prune(&t->walk);
        return;
    }
    // The tree was changed meanwhile, and this is where the copies go.
    if (t->dst_there && st->id.ino == t->dst_id.ino && st->id.gen == t->dst_id.gen) {
        cp_tree_refuse(sh, j, src, "a directory can't be copied into itself");
        walk_prune(&t->walk);
        return;
    }
    uint16_t *mode = &t->mode[walk_depth(&t->walk) - 1];
    *mode = 0;
    int kind = kind_at(who, j->dst_path);
    fs_err_t err = kind == FS_KIND_DIR ? FS_OK : kind >= 0 ? FS_NOTDIR : FS_NOENT;
    if (kind < 0) {
        files_note_change(sh, j->dst_path);
        // Private, then with the source's bits under the mask, and the owner's own until all is in it.
        err = fs_mkdir_flags(who, j->dst_path, FS_O_PRIVATE);
        if (err == FS_OK) {
            *mode = (uint16_t)((st->mode & 0777u & ~FS_UMASK) | CP_MADE_DIR);
            err = fs_set_mode(who, j->dst_path, (*mode & 0777u) | 0700u);
        }
    }
    fs_stat_t to;
    if (err == FS_OK && !t->dst_there && (err = fs_stat(who, j->dst_path, &to)) == FS_OK) {
        t->dst_id = to.id;
        t->dst_there = true;
    }
    if (err != FS_OK) {
        cp_tree_refuse(sh, j, j->dst_path, fs_strerror(err));
        walk_prune(&t->walk);
        if (err == FS_NOSPC)
            cp_stop(sh, j, fs_strerror(err));
        return;
    }
    t->dirs++;
}

// The next entry of the tree: one step of the walk, and what it asks for.
static __attribute__((noinline)) void cp_tree_next(shell_t *sh, cp_job_t *j) {
    cp_tree_t *t = j->tree;
    fs_stat_t st;
    int err;
    switch (walk_next(&t->walk, &st, &err)) {
    case WALK_ENTER:
        cp_tree_dir(sh, j, &st);
        break;
    case WALK_FILE:
        if (st.kind != FS_KIND_FILE)
            cp_tree_refuse(sh, j, walk_path(&t->walk), st.kind == FS_KIND_LINK ? "a link: not copied"
                                                                               : "not a file: not copied");
        else if (!cp_tree_dst(j))
            cp_tree_refuse(sh, j, walk_path(&t->walk), "path too long");
        else if (!cp_file(sh, j, walk_path(&t->walk), walk_path(&t->walk), st.mode))
            t->all = false;
        break;
    case WALK_LEAVE: {
        uint16_t mode = t->mode[walk_depth(&t->walk)];
        if (mode & CP_MADE_DIR && (mode & 0700u) != 0700u && cp_tree_dst(j)) {
            fs_err_t e = fs_set_mode(files_cred(sh), j->dst_path, mode & 0777u);
            if (e != FS_OK)
                cp_tree_refuse(sh, j, j->dst_path, fs_strerror(e));
        }
        break;
    }
    case WALK_ERROR:
        files_say(sh, true, "cp: ", walk_path(&t->walk), err == WALK_TOO_LONG ? "/" : "",
                  err == WALK_TOO_LONG ? st.name : "", ": ", walk_strerror(err), NULL);
        shell_job_failed(sh);
        t->all = false;
        break;
    case WALK_MORE:
        break;
    case WALK_END:
        cp_tree_end(sh, j, NULL);
        break;
    }
}

// Begin the next source: a file's copy, or with -r a directory's walk. False (said, the command failed) if it
// can't be.
static bool cp_open(shell_t *sh, cp_job_t *j, const char *a) {
    const fs_cred_t *who = files_cred(sh);
    char src[PATH_LEN];
    if (!path_resolve(j->dir, a, src, sizeof(src)))
        return cp_refuse(sh, a, "path too long");
    // The source's ".." first: what follows would speak of the path as resolved.
    fs_err_t err = asdir_dots(who, j->dir, a);
    if (err != FS_OK)
        return cp_refuse(sh, a, fs_strerror(err));
    samepath_t same;
    samepath_stat_t ss;         // what the lookups found of src: no second lookup (#1011)
    if (!(j->tree && path_ends_in_dots(a)
              ? dest_of_dots(sh, j, src, &same, &ss)
              : dest_for(sh, "cp", j->dir, src, j->names[j->n], j->n > 1, j->dst_path, &same, &ss)))
        return false;
    // (same: samepath_move(src, dst), from dest_for(): the same path, or the same inode.)
    if (same == SAMEPATH_SAME) {
        if (j->n > 1)
            return cp_refuse(sh, a, "source and destination are the same");
        shell_eprintf(sh, "cp: source and destination are the same\n");
        shell_job_failed(sh);
        return false;
    }
    // A path too long to compare wasn't looked at in full: it is looked up by itself.
    bool dir = same == SAMEPATH_TOO_LONG ? kind_at(who, src) == FS_KIND_DIR
                                         : ss.found && ss.st.kind == FS_KIND_DIR;
    if (strcmp(src, "/") == 0 || dir) {
        if (!j->tree)
            return cp_refuse(sh, a, "is a directory (-r copies it)");
        if (same != SAMEPATH_APART)
            return cp_refuse(sh, a, same == SAMEPATH_INSIDE ? "a directory can't be copied into itself"
                                                            : "path too long");
        cp_tree_start(j, who, src);
        return true;
    }
    err = asdir_check(who, j->dir, a, src);
    if (err != FS_OK)
        return cp_refuse(sh, a, fs_strerror(err));
    return cp_file(sh, j, a, src, ss.found ? ss.st.mode : FS_MODE_FILE);
}

// The open copy ends: whole (err FS_OK, not cancelled or gone: installed over <to>), or not.
// The words for a failure are fs_strerror()'s (a short write's FS_NOSPC: "the card is full").
static void cp_close(shell_t *sh, cp_job_t *j, fs_err_t err, bool cancel, bool gone) {
    j->open = false;
    fs_close(&j->src);
    fs_err_t cr = fs_close(&j->dst);
    if (err == FS_OK)
        err = cr;
    cp_tree_t *t = j->tree && j->tree->on ? j->tree : NULL;
    const char *a = t ? walk_path(&t->walk) : j->names[j->next - 1];
    bool many = cp_named(j);
    if (gone) {
        // The files are gone with the old mount, and the destination's name is another card's:
        // stop, deleting nothing (#446).
        shell_eprintf(sh, "cp: stopped after %llu of %llu bytes: " FILES_CARD_CHANGED "\n",
                     (unsigned long long)j->done, (unsigned long long)j->size);
        shell_job_failed(sh);
    } else if (cancel || err != FS_OK) {
        // Removed only while it is the file made: the destination is untouched. It can fail too
        // (a card gone read-only).
        fs_err_t gone_err;
        int at_part = made_at(files_cred(sh), j->part_path, &j->part_id, &gone_err);
        if (at_part == MADE_SAME)
            gone_err = fs_remove(files_cred(sh), j->part_path);
        bool removed = gone_err == FS_OK || no_name(gone_err);
        if (!cancel && many)
            files_say(sh, true, "cp: ", a, ": ", fs_strerror(err), NULL);
        else if (!cancel)
            shell_eprintf(sh, "cp: %s\n", fs_strerror(err));
        char at[80];
        snprintf(at, sizeof(at), "cp: stopped after %llu of %llu bytes; partial copy ",
                 (unsigned long long)j->done, (unsigned long long)j->size);
        if (at_part == MADE_GONE)
            files_say(sh, true, at, "not found: ", j->part_path, NULL);
        else if (at_part != MADE_OTHER && removed)
            files_say(sh, true, at, "removed", NULL);
        else
            files_say(sh, true, at, "left in ", j->part_path, ": ",
                      at_part == MADE_OTHER ? "another file is in the temporary file's place"
                                            : fs_strerror(gone_err), NULL);
        shell_job_failed(sh);
        if (t)
            t->all = false;
        if (err == FS_NOSPC)
            cp_stop(sh, j, fs_strerror(err));
    } else {
        const char *why;
        // A new <to> gets the source's bits under the mask; a <to> that is there keeps its own
        // (cp onto a script leaves it marked to run).
        files_install_t r = files_install_part(sh, "cp", "copy", j->part_path, &j->part_id,
                                               j->dst_path, true, j->src_mode, &why);
        if (r != FILES_INSTALLED) {
            if (r == FILES_NOT_INSTALLED)
                files_remove_made(sh, "cp", files_cred(sh), j->part_path, &j->part_id);
            files_say(sh, true, "cp: ", j->dst_path, ": ", why, NULL);
            shell_job_failed(sh);
            if (t)
                t->all = false;
            if (!strcmp(why, fs_strerror(FS_NOSPC)))
                cp_stop(sh, j, why);
            return;
        }
        if (j->n > 1)                           // (cp_made_room())
            j->made[j->n_made++] = stored_hash(j->dst_path);
        if (t) {                                // counted: cp_tree_end() says it
            t->files++;
            t->bytes += j->done;
            return;
        }
        uint64_t us = time_us_64() - j->t0;
        char line[96];
        snprintf(line, sizeof(line), "copied %llu bytes in %llu ms (%llu KB/s)",
                 (unsigned long long)j->done, (unsigned long long)(us / 1000),
                 (unsigned long long)(us ? j->done * 1000000 / 1024 / us : 0));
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
            const bool in_tree = j->tree && j->tree->on;
            if (!in_tree && j->next == j->n)
                break;
            if (!shell_job_room(sh, CP_ROOM))
                return true;                        // wait for the client to read
            if (in_tree) {
                cp_tree_next(sh, j);
                continue;
            }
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
            if (gone && !(j->tree && j->tree->on))
                shell_eprintf(sh, "cp: stopped: " FILES_CARD_CHANGED "\n");
            shell_job_failed(sh);
        }
        if (j->tree && j->tree->on)
            cp_tree_end(sh, j, cancel ? shell_stop_reason(sh) : FILES_CARD_CHANGED);
        not_reached(sh, "cp", cancel ? shell_stop_reason(sh) : FILES_CARD_CHANGED,
                    j->n - j->next, "source", "sources");
    } else if (j->open) {
        fs_err_t err = files_sync_if_due(&j->dst, &j->synced_at);
        if (err != FS_OK)
            cp_close(sh, j, err, false, false);     // the next step ends it, or opens the next
        else
            shell_job_ready(sh);                    // the copy goes on: no sleep (#1079)
        return true;
    } else if (j->next < j->n || (j->tree && j->tree->on)) {
        shell_job_ready(sh);                        // the next file is ready: no sleep (#1079)
        return true;
    }
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j->tree);
    heap_release(HEAP_FILES, j->made);
    return job_done(j, j->hold);
}

static void cmd_cp(shell_t *sh, int argc, char **argv) {
    static const char usage[] = "cp [-r] <from> <to>, cp [-r] <from>... <dir>";
    unsigned given = 0;
    int last = 0;
    if (!path_options(sh, &argc, &argv, "rR", &given, &last, usage) ||
        !path_args(sh, argc, argv, 2, argc - 1, usage) ||
        !sources_fit(sh, "cp", argc, argv))
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    cp_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    if (j && given)
        j->tree = fs_files_zalloc(HEAP_FILES, sizeof(*j->tree));
    char **copy = j && (j->tree || !given) ? files_copy_names(argc - 1, (const char *const *)argv + 1) : NULL;
    if (!copy) {
        shell_eprintf(sh, "cp: out of memory\n");
        shell_job_failed(sh);
        if (j)
            heap_release(HEAP_FILES, j->tree);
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
        if (fs_readdir_name(&d, &st) != FS_OK || !st.name[0])     // no inode read: names only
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
static void run_cd(shell_t *sh, int argc, char **argv) {
    if (path_args(sh, argc, argv, 0, 1, "cd [dir]"))
        cmd_cd(sh, argv[1]);
}

static void run_cat(shell_t *sh, int argc, char **argv) {
    static const char usage[] = "cat <file>..., or <command> | cat [-] [<file>...]";
    static const char *const pipe[] = {"-"};
    unsigned given = 0;
    int last = 0;
    if (!path_options(sh, &argc, &argv, "", &given, &last, usage))
        return;
    if (argc == 1 && shell_input_piped(sh))
        cat_start(sh, "cat", 1, pipe, false);
    else if (path_args(sh, argc, argv, 1, argc - 1, usage))
        cat_start(sh, "cat", argc - 1, (const char *const *)argv + 1, false);
}

// `cat-files <filter> <file>...`: what fileform_rewrite() makes of a filter's file form
// (`grep x a b` runs as `cat-files grep a b | grep x`). cat over the files, its messages named
// for the filter, the file marks on (cat_job_t). Hidden: never offered, nothing to type.
static void run_cat_files(shell_t *sh, int argc, char **argv) {
    if (argc < 3) {
        shell_eprintf(sh, "usage: cat-files <filter> <file>...\n");
        shell_job_misused(sh);
        return;
    }
    cat_start(sh, argv[1], argc - 2, (const char *const *)argv + 2, true);
}

static void run_mkdir(shell_t *sh, int argc, char **argv) {
    static const char usage[] = "mkdir [-p] <dir>...";
    unsigned parents = 0;
    int last = 0;
    if (!path_options(sh, &argc, &argv, "p", &parents, &last, usage) ||
        !path_args(sh, argc, argv, 1, argc - 1, usage))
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
    j->parents = parents;
    j->n = argc - 1;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    job_start(sh, mkdir_step, j, &j->hold);
}

static void run_pwd(shell_t *sh, char *args) { (void)args; shell_printf(sh, "%s\n", sh->cwd); }

const shell_cmd_t files_commands[] = {
    {"cd", NULL, run_cd, NULL, SHELL_PATH | SHELL_GLOB | SHELL_DIR},
    {"pwd", run_pwd, NULL, NULL, 0},
    {"cat", NULL, run_cat, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {FILEFORM_CAT, NULL, run_cat_files, NULL, SHELL_HIDDEN},
    {"cp", NULL, cmd_cp, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
    {"mv", NULL, cmd_mv, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
    {"mkdir", NULL, run_mkdir, NULL, SHELL_PATH | SHELL_GLOB | SHELL_DIR},
    {0},
};

void files_help(shell_t *sh) {
    shell_printf(sh, "ls [-aAlnhFdtSr1] [path]  list directories (and files) on the SD card\n");
    shell_printf(sh, "cd [dir], pwd     change / show the working directory\n");
    shell_printf(sh, "cat <file>...     print files, or after a '|' what comes in (Ctrl-C stops)\n");
    shell_printf(sh, "cp [-r] <from> <to>  copy a file (-r: a tree); cp <from>... <dir>\n");
    shell_printf(sh, "mv <from> <to>    move or rename; mv <from>... <dir>\n");
    shell_printf(sh, "rm [-rf] <path>... delete files or empty directories; -r whole trees\n");
    shell_printf(sh, "mkdir [-p] <dir>...  create directories (-p: and those above)\n");
    shell_printf(sh, "chmod [-R] <mode> <path>...  change modes (the owner, root)\n");
    shell_printf(sh, "chown [-R] <user>[:<group>] <path>...  change owners (root)\n");
    shell_printf(sh, "du [-sh] [path]   sizes of directory trees: bytes, space on the card\n");
    shell_printf(sh, "find [dir] [-name <pattern>] [-type f|d]  the paths below a directory\n");
    shell_printf(sh, "df [-h]           the card's size and free space\n");
    shell_printf(sh, "rmdir <dir>...    delete empty directories\n");
    shell_printf(sh, "cmp [-s] <a> <b>  do two files have the same bytes?\n");
    shell_printf(sh, "echo [-n] <text>  print the text (> file, >> file: into a file)\n");
    shell_printf(sh, "sh <file>         run a file of command lines (stops at a failed one)\n");
    shell_printf(sh, "sha256sum <file>  print a file's SHA-256 (also sha1sum, sha512sum)\n");
    shell_printf(sh, "sha256sum -c <list> check files against a list of checksums\n");
}
