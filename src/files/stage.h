// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writing a file SOS keeps (docs/design/fs-layout.md §4): staged in the staging directory of its
// tree, then renamed over its target in one step, so a power cut leaves either the old file or
// the new one, and a sweep at mount empties the staging directories. Pure C over the file layer
// (src/fs/fs.h), host tested over its card in memory and, with power cut after every write, an
// ext4 RAM disk (tests/test_stage.c and its twin).
//
// The staging directory has the protection of its target (a staged file can't be swapped by
// someone who couldn't write the target), and below /var/tmp is the stager's own (permissions.md
// §5: no user guesses or takes another's stage names):
//   /sys/**                         -> /sys/tmp
//   /var/conf/**                    -> /var/conf/tmp
//   /var/mail/**, /var/lua/**       -> /var/tmp/<uid>, 0700 and the user's; root's and the
//                                      system's /var/tmp/0
// The user's own files aren't staged: they keep their temporaries beside the file.
//
// A replace, `<n>` a name unique in the staging directory:
//   1. write tmp/<n>.new, close it;                                 stage_open(), fs_write()
//   2. rename tmp/<n>.new over the target (fs_rename() with         stage_commit()
//      FS_RENAME_REPLACE when there is one): one transaction, which moves the old file to the
//      ext4 backend's removal directory; the backend removes it (ext4.md §5.2, patch 3).
// A cut in step 1 leaves the target as it was and a .new for the sweep; a cut in step 2 leaves
// the old file or the new one at the target, and maybe a .new for the sweep.
//
// Every name a stage changes goes through the file layer as the cred stage_open() was given (the
// caller's: FS_SYSTEM for a fixed source, else its shell's, files_cred()), kept in the stage_t;
// the stage keeps its state in the caller's stage_t, none in the module (ext4.md §4.6 rule 7)
// but the name counter (stage.c says why).
//
// Results are the layer's (fs_err_t, worded by fs_strerror()): a short write is FS_NOSPC.

#ifndef SOS_STAGE_H
#define SOS_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "fs/fs.h"

#define STAGE_PATH_MAX 256
#define STAGE_DIR_MAX 24                // a staging directory: /var/tmp/<uid> the longest

typedef struct {
    fs_file_t f;                        // tmp/<n>.new, open for writing after stage_open()
    fs_cred_t who;                      // whose stage: every name it changes is changed as this
    bool open;
    bool closed;                        // stage_close() done: complete, not yet committed
    char tmp[STAGE_DIR_MAX];            // the staging directory
    char name[12];                      // <n>
    char target[STAGE_PATH_MAX];
    fs_card_t card;                     // fs_card_id() at stage_open() (#446)
    uint32_t hold;                      // the files hold while .new is open (files/holds.h)
} stage_t;

// The staging directory for `target` (absolute, resolved) when `who` stages it, into `out`
// (`cap` bytes; NULL: only the answer): false if the target isn't in a staged tree.
bool stage_dir_for(const fs_cred_t *who, const char *target, char *out, size_t cap);
// /var/tmp/<uid> for `who` (0 for root and the system), whatever it stages. Inline, for the
// callers that put a file of their own there (mail's view files) without the rest of stage.c.
static inline void stage_user_dir(const fs_cred_t *who, char *out, size_t cap) {
    snprintf(out, cap, "/var/tmp/%u", fs_cred_is_root(who) ? 0u : (unsigned)who->uid);
}

// Is `dir`, a staging directory of `who`'s (stage_user_dir()), really theirs: a directory, owned by
// `who` (uid 0 for root and the system), mode 0700? Else FS_ACCES (or why the stat failed): a
// /var/tmp/<uid> that someone else made first is not written into (permissions.md §5).
fs_err_t stage_user_dir_check(const fs_cred_t *who, const char *dir);

// `who`'s staging directory made if it is missing: /var/tmp is root's, so the firmware makes it,
// private and given to `who` (a path it named itself); one that is there is left alone (check it
// with stage_user_dir_check()). For the callers that put a file of their own there.
fs_err_t stage_user_dir_make(const fs_cred_t *who);

// Step 1's start: make the staging directory if needed and open tmp/<n>.new for writing (write
// with fs_write(&s->f, ...)), all as `who`, which every later step of this stage uses too. FS_OK,
// or why not (FS_INVAL: the target isn't in a staged tree). While
// .new is open the stage holds the files layer (files_hold(), so `sd unmount` and `sd format`
// refuse, #849): taken when it opens, given back when it closes, in stage_close(),
// stage_abort() or a commit, whatever the outcome. A stage that is opened must end in one of
// them (as its file handle must be closed anyway). The stage_t must not move while .new is
// open: the layer knows a handle by its address.
fs_err_t stage_open(stage_t *s, const fs_cred_t *who, const char *target);

// Step 1's end without committing: close .new, for a caller that checks the complete file
// first (read it at stage_new_path()). Then stage_commit() or stage_abort(). On failure the
// staged file is removed.
fs_err_t stage_close(stage_t *s);
void stage_new_path(const stage_t *s, char *out, size_t cap);

// A stage opened on a card that has since been pulled and mounted again (#446) touches no path
// afterwards: stage_close() and stage_commit() return FS_STALE and stage_abort() deletes
// nothing, since the staging directory's names are another card's now (whatever was staged on the
// old card is the sweep's when it comes back).

// The rest: close .new (step 1's end) unless stage_close() did, then step 2. The target's
// directory must exist. FS_OK once the new file is in place; otherwise the target is as it was
// (or, on a card that failed after the replace reached it, the new file) and the staged file is
// removed (as far as a failed card allows: the sweep removes the rest).
// A directory at the target is FS_EXIST.
fs_err_t stage_commit(stage_t *s);

// stage_commit() for a new file only: FS_EXIST if the target exists by now (it is kept and the
// staged file removed), so a file made since the caller chose the name is never replaced (#556).
fs_err_t stage_commit_new(stage_t *s);

// Give up: close and delete .new. The target is untouched.
void stage_abort(stage_t *s);

// The layout's directories (docs/design/permissions.md §5, fs-layout.md §2), with their modes,
// all root's: / 0755, /home, /sys/{bin,man,tz}, /var/{conf,conf/tls,mail,lua,lua/lib,man}
// and /var/tmp 0755, /root, /sys/log, /sys/tmp, /var/conf/mail, /var/conf/tmp and /lost+found 0700,
// /var/inbox 1777. `made`: false for the top and lost+found, which a format makes.
typedef struct {
    const char *path;
    uint16_t mode;
    bool made;
} stage_layout_t;
const stage_layout_t *stage_layout(size_t *n);

// The runtimes' gates (docs/design/groups.md §5): one empty file per runtime in /sys/bin, root's,
// whose mode says who may start the runtime. `mode` is its default (decisions 4 and 5): what
// the layout and `sd adopt` give it. Where there is no gate to read, the runtime is root's alone. Lua's is 0755, and nothing asks it since Lua left the firmware; native programs' is 0700.
typedef struct {
    const char *name;                   // the runtime: "lua"
    const char *path;                   // CARD_SYS_BIN "/" name
    uint16_t mode;
} stage_gate_t;
const stage_gate_t *stage_gates(size_t *n);
const stage_gate_t *stage_gate_find(const char *name);     // NULL for none

// What stage_gate_put() did.
typedef enum {
    STAGE_GATE_KEPT,                    // it was there: its owner and mode left alone (or already right)
    STAGE_GATE_MADE,                    // it was missing: made, root's, at its default mode
    STAGE_GATE_RESET,                   // `reset`: its owner or mode put back to the default
} stage_gate_done_t;

// Make the gate if it is missing (a regular file, root's at its default mode: a failure removes
// what it made, so a half-made gate never narrows a runtime by accident). One that is there is
// left as it is, its owner and mode being root's choice (§5.2); with `reset` they are put back
// to the default (`sd adopt`). FS_EXIST for a gate that isn't a regular file (left as it is), or
// the failure. `done`, if not NULL, says what was done. Made as `who` (the firmware's
// FS_SYSTEM).
fs_err_t stage_gate_put(const fs_cred_t *who, const stage_gate_t *g, bool reset,
                        stage_gate_done_t *done);

// Whether `starter` may start the runtime of gate `g` (§5): it may execute the file, by the access
// test of permissions.md §3 with the credential's groups, root passing when at least one execute
// bit is set. Read as the system, so a narrowed /sys/bin hides nothing. It never mounts a card.
// A gate that isn't read from an adopted card is closed to everyone but root: false (true for
// root), and *why says why: FS_NOCARD for no card mounted or one that isn't adopted (or a card
// gone while asking), FS_NOENT or FS_NOPATH for no such file, FS_EXIST for not a regular file, or
// the read's failure. Else *why is FS_OK. `why` may be NULL.
bool stage_gate_allows(const fs_cred_t *starter, const stage_gate_t *g, fs_err_t *why);

// The directory `path` owned by `uid` (gid the same) and at `mode`, changed as `who` only where
// it differs: FS_OK (and *changed, if not NULL, says whether anything was), FS_EXIST for a file
// there, or the failure.
fs_err_t stage_put_right(const fs_cred_t *who, const char *path, unsigned mode, uint16_t uid,
                         bool *changed);

// The layout as `sd format` makes it on a new card, made as `who` (the firmware's FS_SYSTEM),
// each directory root's at its mode, the top and lost+found narrowed. Ones that exist are fine;
// a file where one goes is a failure (FS_EXIST: every stage into it would fail later, #555).
// FS_OK, or the first failure, with the path that failed copied into `where` (`cap` bytes, cut
// to fit; "" when nothing failed). STAGE_WHERE_MAX holds every path the layout makes.
#define STAGE_WHERE_MAX 32
fs_err_t stage_make_layout(const fs_cred_t *who, char *where, size_t cap);

// A directory of uid:gid's at 0700 appears at `path`, or nothing does: it is made and given its
// owner under /var/conf/tmp and renamed into place (the card's layout is there). Made in place it
// would be root's between the two, and after a reset or a failure there left so: one that is
// another's is never taken, so that root's own can't be. FS_EXIST: something is at `path`.
fs_err_t stage_make_user_dir(const char *path, uint16_t uid, uint16_t gid);

// At mount: empty /sys/tmp, /var/conf/tmp and the files at /var/tmp's top (an image's from before
// the staging per user), as `who` (the firmware's FS_SYSTEM), a bounded
// number of files a directory and mount: a .new a cut left, the leftovers of an image from
// before the replace by one rename (a .dst record, a .old), anything else. None is acted on.
// Directories in them are left. `say` gets a line for a staging directory that can't be read,
// or for no memory to sweep; NULL: nothing said. It is called with no layer call in progress
// (ext4.md §4.6 rule 8). Returns how many files were removed.
typedef void (*stage_say_fn)(const char *line, void *arg);
unsigned stage_sweep(const fs_cred_t *who, stage_say_fn say, void *arg);
// One staging directory, swept the same way as `who`: a user's /var/tmp/<uid> as that user
// (files/owners.c drives them).
unsigned stage_sweep_dir(const fs_cred_t *who, const char *dir, stage_say_fn say, void *arg);

#endif
