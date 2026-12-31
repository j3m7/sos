// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// chmod and chown (docs/design/permissions.md §3, §10), and the users' names `ls -l` shows. Each
// is a shell job over the tree walker (walk.h), as `du` is: a bounded amount of work per
// main-loop pass, Ctrl-C and a card change stop it. Without -R only the paths named are changed;
// with it everything below a directory too, the directory first. A link or a special file met on
// the way is passed over (the layer follows none). Changes go through the file layer as the shell
// (files_cred()), which refuses a mode to anyone but the file's owner and root, and an owner to
// anyone but root (fs_set_mode(), fs_set_owner()).

#include "files/asdir.h"
#include "files/modes.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/walk.h"

#define PATH_LEN  256           // a typed path, resolved: up to 255 bytes, and its NUL. -R's walk
                                // below it reaches further (WALK_PATH_LEN, #1427).
#define ARGS_MAX  8             // paths per command
#define STEP_US   20000         // work per job step before letting the main loop run
#define STEP_MAX  64            // and at most this many walk steps
#define LINE_MAX  (WALK_PATH_LEN + 256 + 96)    // a message at most: a walked directory, a name
                                                // (255 bytes), why
_Static_assert(LINE_MAX <= SHELL_ROOM_MAX, "an output offers that much when it is empty");
#define SPEC_MAX  32
#define CHMOD_USAGE "chmod [-R] <mode> <path>..."
#define CHOWN_USAGE "chown [-R] <user>[:<group>] <path>..."

// --- the mode -----------------------------------------------------------------------------------

static bool is_octal(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 4)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '7')
            return false;
    return true;
}

static unsigned octal(const char *s) {
    unsigned v = 0;
    for (; *s; s++)
        v = v * 8 + (unsigned)(*s - '0');
    return v;
}

// One clause of a symbolic mode, [ugoa]*([+-=][rwxXt]*)+, from *p to its ',' or end: applied to
// *mode when `mode` isn't NULL. False if it isn't one; *why says why.
static bool clause(const char **p, unsigned *mode, bool dir, const char **why) {
    const char *s = *p;
    unsigned who = 0;
    for (; *s && strchr("ugoa", *s); s++)
        who |= *s == 'u' ? 0700u : *s == 'g' ? 0070u : *s == 'o' ? 0007u : 0777u;
    // No class named: all three, but not the mask's bits (Unix's umask, here fixed).
    unsigned mask = who ? who : 0777u & ~FS_UMASK;
    if (!*s || !strchr("+-=", *s)) {
        *why = "expected +, - or = in the mode";
        return false;
    }
    while (*s && strchr("+-=", *s)) {
        char op = *s++;
        unsigned bits = 0;
        bool sticky = false;
        for (; *s && *s != ',' && !strchr("+-=", *s); s++) {
            switch (*s) {
            case 'r': bits |= 0444; break;
            case 'w': bits |= 0222; break;
            case 'x': bits |= 0111; break;
            case 'X':
                if (dir || (mode && (*mode & 0111)))
                    bits |= 0111;
                break;
            case 't': sticky = true; break;
            case 's':
                *why = "set-uid and set-gid are not used";
                return false;
            default:
                *why = "a mode's letters are r, w, x, X and t";
                return false;
            }
        }
        if (!mode)
            continue;
        bits &= mask;
        if (op == '+') {
            *mode |= bits | (sticky ? FS_MODE_STICKY : 0);
        } else if (op == '-') {
            *mode &= ~(bits | (sticky ? FS_MODE_STICKY : 0));
        } else {
            // With no class `=` clears all nine bits and sets the mask's: `=r` is 0444.
            *mode = (*mode & ~(who ? who : 0777u)) | bits;
            if (sticky)
                *mode |= FS_MODE_STICKY;
            else if (!who || (who & 0007))
                *mode &= ~FS_MODE_STICKY;           // `=` and `o=` clear it, as Unix's
        }
    }
    *p = s;
    return true;
}

// The whole of a symbolic mode; *mode as for clause().
static bool symbolic(const char *spec, unsigned *mode, bool dir, const char **why) {
    const char *p = spec;
    for (;;) {
        if (!clause(&p, mode, dir, why))
            return false;
        if (!*p)
            return true;
        p++;                                        // ','
        if (!*p) {
            *why = "a mode ends in ','";
            return false;
        }
    }
}

const char *modes_check(const char *spec) {
    if (is_octal(spec))
        return (octal(spec) & FS_MODE_SETID) ? "set-uid and set-gid are not used" : NULL;
    if (*spec >= '0' && *spec <= '9')
        return "an octal mode is up to four digits of 0 to 7";
    const char *why = NULL;
    return symbolic(spec, NULL, false, &why) ? NULL : why;
}

unsigned modes_apply(const char *spec, unsigned old, bool dir) {
    if (is_octal(spec))
        return (old & FS_MODE_SETID) | octal(spec);
    unsigned mode = old & 07777;
    const char *why = NULL;
    return symbolic(spec, &mode, dir, &why) ? mode : old;
}

// --- the users' names -------------------------------------------------------------------------

// For `ls -l` (files.h): the name of the user with `uid` in the users table, "root" for 0.
const char *files_user_name(uint16_t uid) {
    if (uid == FS_UID_NOBODY)
        return "nobody";                    // the unprivileged credential's (users.md §7)
    return config_user_name(settings(), uid);
}

int files_user_uid(const char *name) {
    return config_user_find(settings(), name);
}

// A gid's name: a user's own group has the user's name (a user's gid is their uid), else a
// group's (docs/design/groups.md §3).
const char *files_group_name(uint16_t gid) {
    const char *name = files_user_name(gid);
    return name ? name : config_group_name(settings(), gid);
}

int files_group_gid(const char *name) {
    int gid = files_user_uid(name);
    return gid >= 0 ? gid : config_group_find(settings(), name);
}

// The groups a credential carries (files.h, groups.md §3.1): the configuration's.
_Static_assert(FS_CRED_GROUPS_MAX >= CONFIG_MAX_GROUPS, "a credential has room for every group");

unsigned files_user_groups(uint16_t uid, uint16_t *gids) {
    return config_user_groups(settings(), uid, gids);
}

// A user's uid by name, or -1.
static int user_uid(const char *name) {
    return files_user_uid(name);
}

// --- the jobs -----------------------------------------------------------------------------------

typedef struct {
    walk_t walk;
    char path[ARGS_MAX][PATH_LEN];  // resolved
    char arg[ARGS_MAX][PATH_LEN];   // as typed, for messages
    int nargs, cur;
    bool chown, recursive, failed;
    char spec[SPEC_MAX];            // chmod's mode
    uint16_t uid, gid;              // chown's
    bool set_uid, set_gid;          // which of them
    bool record;                    // the argument's walk made a change root's record keeps
    bool early;                     // -R changed the directory the walk is entering before it did
    shell_t *sh;
    files_hold_t hold;
    const fs_cred_t *who;           // the shell's (files_cred()): every change is made as it
} modes_job_t;

static const char *cmd_of(const modes_job_t *j) {
    return j->chown ? "chown" : "chmod";
}

static void say(shell_t *sh, const modes_job_t *j, const char *path, const char *why) {
    files_say(sh, true, cmd_of(j), ": ", path, ": ", why, NULL);
}

// "<cmd>: <dir>/<name>: <why>", for a name the walk couldn't join to its directory. Not inlined:
// the longer call's words are on the stack only while it runs, not in modes_step()'s frame.
static __attribute__((noinline)) void say_entry(shell_t *sh, const modes_job_t *j,
                                                const char *dir, const char *name,
                                                const char *why) {
    files_say(sh, true, cmd_of(j), ": ", dir, "/", name, ": ", why, NULL);
}

// The words for a refusal: the layer's FS_ACCES is a directory on the way that can't be entered, or
// the owner's: only the owner and root change a mode, and only root an owner.
static const char *why_not(const modes_job_t *j, fs_err_t err) {
    if (err != FS_ACCES)
        return fs_strerror(err);
    return j->chown ? "only root changes owners" : "not the owner (or root)";
}

// Whether `path` (absolute, as path_resolve() leaves it) is /sys/bin or in it: the runtimes' gates
// (groups.md §5), whose every change of mode or owner is recorded.
static bool in_gates(const char *path) {
    size_t n = sizeof(CARD_SYS_BIN) - 1;
    return !strncmp(path, CARD_SYS_BIN, n) && (path[n] == '/' || path[n] == '\0');
}

// One entry changed; `st` its stat as the walk read it. Links and special files are passed over.
// The change is made by path, and a directory above may have been renamed since the walk opened
// the one it reads: so the path is looked up again here, in the same pass as the change, the change
// is worked out from what is there now (left in `st`), and an entry that is no longer the one read
// is left alone. "/" has no walked identity and can't be renamed.
static void change(shell_t *sh, modes_job_t *j, const char *path, fs_stat_t *st) {
    if (st->kind != FS_KIND_FILE && st->kind != FS_KIND_DIR)
        return;
    bool root = !strcmp(path, "/");
    fs_id_t read = st->id;
    fs_err_t err = fs_stat(j->who, path, st);
    if (err != FS_OK && root) {
        *st = (fs_stat_t){.kind = FS_KIND_DIR};     // as the walk gives it
        err = FS_OK;
    }
    if (err == FS_OK && !root && (st->id.ino != read.ino || st->id.gen != read.gen)) {
        say(sh, j, path, "changed meanwhile: left as it is");
        j->failed = true;
        return;
    }
    if (err != FS_OK) {
        // (nothing to work it out from)
    } else if (j->chown) {
        err = fs_set_owner(j->who, path, j->set_uid ? j->uid : st->uid,
                           j->set_gid ? j->gid : st->gid);
    } else {
        err = fs_set_mode(j->who, path, modes_apply(j->spec, st->mode, st->kind == FS_KIND_DIR));
    }
    if (err != FS_OK) {
        say(sh, j, path, why_not(j, err));
        j->failed = true;
    } else if (j->chown || (fs_cred_is_root(j->who) && st->uid != 0) || in_gates(path)) {
        j->record = true;           // a change of owner, root's of someone else's file, or a gate's
    }
}

// -R's: the walk can't open a directory it is about to enter. Its owner (or root) changes it now
// and not after, as its new mode may be what lets it be read.
static bool change_locked(void *ctx, const char *path, fs_stat_t *st) {
    modes_job_t *j = ctx;
    if (!fs_cred_is_root(j->who) && st->uid != j->who->uid)
        return false;
    if ((st->mode & 0500) == 0500)
        return false;               // its owner may open it: what is shut is above it
    change(j->sh, j, path, st);
    j->early = true;
    return true;
}

// Without -R the path alone: looked up and changed, never opened, so a directory its owner can't
// read or enter is changed as a file is.
static void change_named(shell_t *sh, modes_job_t *j, fs_stat_t *st) {
    const char *path = j->path[j->cur];
    fs_err_t err = FS_OK;
    if (!strcmp(path, "/"))
        *st = (fs_stat_t){.kind = FS_KIND_DIR};
    else
        err = fs_stat(j->who, path, st);
    if (err == FS_OK && st->kind != FS_KIND_DIR && path_names_dir(j->arg[j->cur]))
        err = FS_NOTDIR;
    if (err != FS_OK) {
        say(sh, j, j->arg[j->cur], fs_strerror(err));
        j->failed = true;
    } else {
        change(sh, j, path, st);
    }
}

// The walk of the argument at j->cur, begun.
static void begin_walk(modes_job_t *j) {
    walk_start(&j->walk, j->who, j->path[j->cur]);  // fits: path_resolve() kept it under PATH_LEN
    j->walk.locked = change_locked;
    j->walk.locked_ctx = j;
}

// Root's changes are recorded (users.md §8.4): every chown, a chmod by root that changed a file
// that isn't root's, and any change of a gate's mode (groups.md §5: root opening its own gate is
// the most sensitive one); one line per argument, however many entries its walk changed.
static void record(shell_t *sh, modes_job_t *j) {
    if (!j->record)
        return;
    j->record = false;
    char what[SPEC_MAX];
    if (!j->chown)
        snprintf(what, sizeof what, "%s", j->spec);
    else if (j->set_uid && j->set_gid)
        snprintf(what, sizeof what, "%u:%u", j->uid, j->gid);
    else if (j->set_uid)
        snprintf(what, sizeof what, "%u", j->uid);
    else
        snprintf(what, sizeof what, ":%u", j->gid);
    shell_log_change(sh, "files: %s%s %s %.200s", cmd_of(j), j->recursive ? " -R" : "",
                     what, j->path[j->cur]);
}

// Start the next argument's walk; false when there is none.
static bool next_arg(shell_t *sh, modes_job_t *j) {
    record(sh, j);
    walk_stop(&j->walk);
    if (++j->cur >= j->nargs)
        return false;
    memset(&j->walk, 0, sizeof(j->walk));
    begin_walk(j);
    return true;
}

static bool modes_end(shell_t *sh, modes_job_t *j, const char *stopped) {
    if (stopped) {
        files_say(sh, true, cmd_of(j), ": stopped (", stopped, ")", NULL);
        j->failed = true;
    }
    if (j->cur < j->nargs)
        record(sh, j);                      // stopped in an argument: what it changed so far
    walk_stop(&j->walk);
    if (j->failed)
        shell_job_failed(sh);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool modes_step(shell_t *sh, void *arg, bool cancel) {
    modes_job_t *j = arg;
    if (cancel)
        return modes_end(sh, j, shell_stop_reason(sh));
    if (files_card_changed(j->hold))
        return modes_end(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    for (int n = 0; n < STEP_MAX && loop_step_more(t0, time_us_64(), STEP_US, (unsigned)n); n++) {
        if (!shell_job_room(sh, LINE_MAX))
            return true;                    // wait for the client to read
        fs_stat_t st;
        int err;
        if (!j->recursive) {
            change_named(sh, j, &st);
            if (!next_arg(sh, j))
                return modes_end(sh, j, NULL);
            continue;
        }
        walk_event_t e = walk_next(&j->walk, &st, &err);
        int depth = walk_depth(&j->walk);
        bool top = (e == WALK_FILE && depth == 0) || (e == WALK_ENTER && depth == 1);
        switch (e) {
        case WALK_FILE:
        case WALK_ENTER:
            if (top && e == WALK_FILE && path_names_dir(j->arg[j->cur])) {
                say(sh, j, j->arg[j->cur], fs_strerror(FS_NOTDIR));
                j->failed = true;
            } else if (!(e == WALK_ENTER && j->early))
                change(sh, j, top ? j->path[j->cur] : walk_path(&j->walk), &st);
            j->early = false;
            break;
        case WALK_ERROR:
            if (depth == 0)
                say(sh, j, j->arg[j->cur], fs_strerror((fs_err_t)err));
            else if (err == WALK_TOO_LONG)      // the name after its directory, as rm and du say it
                say_entry(sh, j, walk_path(&j->walk), st.name, walk_strerror(err));
            else                                // (too deep: the directory, left as it was)
                say(sh, j, walk_path(&j->walk), walk_strerror(err));
            j->failed = true;
            j->early = false;
            break;
        case WALK_LEAVE:
        case WALK_MORE:
            break;
        case WALK_END:
            if (!next_arg(sh, j))
                return modes_end(sh, j, NULL);
            break;
        }
    }
    shell_job_ready(sh);                    // the walk goes on: no sleep (#1079)
    return true;
}

static void usage(shell_t *sh, const char *words) {
    shell_eprintf(sh, "usage: %s\n", words);
    shell_job_misused(sh);
}

// chown's <user>[:<group>]: the owner, the group, or both ("alice:" is alice's both). A group is
// named by its own name or by a user's, whose own group it is (docs/design/groups.md §3). False,
// said, if a name is no user or no group.
static bool owner_spec(shell_t *sh, char *spec, modes_job_t *j) {
    char *colon = strchr(spec, ':');
    char *owner = spec, *group = NULL;
    if (colon) {
        *colon = '\0';
        group = colon + 1;
        if (!*group)
            group = owner;                  // "alice:"
    }
    if (*owner) {
        int uid = user_uid(owner);
        if (uid < 0) {
            shell_eprintf(sh, "chown: %s: no such user\n", owner);
            shell_job_failed(sh);
            return false;
        }
        j->uid = (uint16_t)uid;
        j->set_uid = true;
    }
    if (group && *group) {
        int gid = files_group_gid(group);
        if (gid < 0) {
            shell_eprintf(sh, "chown: %s: no such user or group\n", group);
            shell_job_failed(sh);
            return false;
        }
        j->gid = (uint16_t)gid;
        j->set_gid = true;
    }
    if (!j->set_uid && !j->set_gid) {
        usage(sh, CHOWN_USAGE);
        return false;
    }
    return true;
}

static void run(shell_t *sh, int argc, char **argv, bool chown) {
    const char *words = chown ? CHOWN_USAGE : CHMOD_USAGE;
    bool recursive = false;
    int i = 1;
    // -R, then the mode or owner. A word such as "-w" that isn't -R is chmod's mode.
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "-R"))
            recursive = true;
        else if (chown || modes_check(argv[i]) != NULL) {
            usage(sh, words);
            return;
        } else {
            break;
        }
    }
    if (argc - i < 2) {
        usage(sh, words);
        return;
    }
    if (argc - i - 1 > ARGS_MAX) {
        shell_eprintf(sh, "%s: at most %d paths\n", chown ? "chown" : "chmod", ARGS_MAX);
        shell_job_failed(sh);
        return;
    }
    const fs_cred_t *who = files_cred(sh);
    if (chown && !fs_cred_is_root(who)) {
        shell_eprintf(sh, "chown: only root changes owners\n");
        shell_job_failed(sh);
        return;
    }
    const char *spec = argv[i++];
    if (!chown) {
        const char *why = strlen(spec) < SPEC_MAX ? modes_check(spec) : "too long";
        if (why) {
            shell_eprintf(sh, "chmod: %s: %s\n", spec, why);
            shell_job_failed(sh);
            return;
        }
    }
    // Holds directory handles: FS_HEAP_FILES, as du's (fs/fs.h)
    modes_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "%s: out of memory\n", chown ? "chown" : "chmod");
        shell_job_failed(sh);
        return;
    }
    j->chown = chown;
    j->recursive = recursive;
    j->who = who;
    j->sh = sh;
    if (chown) {
        char owner[2 * 17 + 2];
        snprintf(owner, sizeof owner, "%s", spec);
        if (strlen(spec) >= sizeof owner || !owner_spec(sh, owner, j)) {
            if (strlen(spec) >= sizeof owner)
                usage(sh, words);
            heap_release(HEAP_FILES, j);
            return;
        }
    } else {
        snprintf(j->spec, sizeof j->spec, "%s", spec);
    }
    j->nargs = argc - i;
    for (int k = 0; k < j->nargs; k++) {
        const char *a = argv[i + k];
        if (!*a || !path_resolve(sh->cwd, a, j->path[k], PATH_LEN)) {
            if (*a)
                shell_eprintf(sh, "%s: path too long\n", cmd_of(j));
            else
                usage(sh, words);
            shell_job_failed(sh);
            heap_release(HEAP_FILES, j);
            return;
        }
        snprintf(j->arg[k], PATH_LEN, "%s", a);
    }
    if (!sdcard_mount(sh)) {
        heap_release(HEAP_FILES, j);
        return;                             // (it said why, and failed the command)
    }
    // An argument whose ".." can't be followed (asdir.h) is said and left out; the rest still go.
    int n = 0;
    for (int k = 0; k < j->nargs; k++) {
        fs_err_t walk = asdir_dots(j->who, sh->cwd, j->arg[k]);
        if (walk != FS_OK) {
            say(sh, j, j->arg[k], fs_strerror(walk));
            j->failed = true;
            continue;
        }
        if (n != k) {
            memcpy(j->path[n], j->path[k], PATH_LEN);
            memcpy(j->arg[n], j->arg[k], PATH_LEN);
        }
        n++;
    }
    j->nargs = n;
    if (!n) {
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    // Root's changes to a protected path are recorded (files_note_change()); a refusal is said
    // by the walk, with the layer's answer.
    for (int k = 0; k < j->nargs; k++)
        files_note_change(sh, j->path[k]);
    j->cur = 0;
    begin_walk(j);
    j->hold = files_hold();
    shell_run_job(sh, modes_step, j);
}

static void run_chmod(shell_t *sh, int argc, char **argv) {
    run(sh, argc, argv, false);
}

static void run_chown(shell_t *sh, int argc, char **argv) {
    run(sh, argc, argv, true);
}

const shell_cmd_t modes_commands[] = {
    {"chmod", NULL, run_chmod, NULL, SHELL_PATH | SHELL_GLOB},
    {"chown", NULL, run_chown, NULL, SHELL_PATH | SHELL_GLOB | SHELL_ROOT},
    {0},
};
