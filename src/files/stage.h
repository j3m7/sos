// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writing a file SOS keeps (docs/design/fs-layout.md §4): staged in the staging directory of its
// tree, then moved into place, so a power cut leaves either the old file or the new one, and a
// sweep at mount settles whatever a cut left. Pure C over the file layer (src/fs/fs.h), host
// tested over its FatFs backend with power cut at every sector write (tests/test_stage.c).
//
// The staging directory has the protection of its target (a staged file can't be swapped by
// someone who couldn't write the target):
//   /sys/**                         -> /sys/tmp
//   /var/conf/**                    -> /var/conf/tmp
//   /var/mail/**, /var/lua/**       -> /var/tmp
// The user's own files aren't staged: they keep their temporaries beside the file.
//
// A replace, `<n>` a name unique in the staging directory:
//   1. write tmp/<n>.new, close it (the close syncs);              stage_open(), fs_write()
//   2. write tmp/<n>.dst: "new" or "replace", and the target path; stage_commit() from here,
//   3. target -> tmp/<n>.old (a replace);                           in one call: nothing yields
//   4. tmp/<n>.new -> target;                                       between them, so two
//   5. delete tmp/<n>.old, then tmp/<n>.dst.                        commits never interleave
// .dst records whether the target existed: a cut inside step 4 of a new file leaves .new and the
// target on the same clusters, which without the record looks like a replace not yet started.
//
// Every name a stage changes goes through the file layer as the cred stage_open() was given (the
// caller's: FS_SYSTEM for a fixed source, else its shell's, files_cred()), kept in the stage_t;
// the stage keeps its state in the caller's stage_t, none in the module (ext4.md §4.6 rule 7)
// but the name counter (stage.c says why).
//
// Results are FatFs's FRESULT still, as the layer's calls inside would have given them through
// FatFs (fs/fs_fresult.h: a short write is FILES_FULL, a name the card has no room for FR_DENIED),
// so the callers, not on the layer yet, word them as before (#1196; #1198 ends it).

#ifndef SOS_STAGE_H
#define SOS_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/fresult.h"
#include "fs/fs.h"

#define STAGE_PATH_MAX 256

typedef struct {
    fs_file_t f;                        // tmp/<n>.new, open for writing after stage_open()
    fs_cred_t who;                      // whose stage: every name it changes is changed as this
    bool open;
    bool closed;                        // stage_close() done: complete, not yet committed
    char tmp[24];                       // the staging directory
    char name[12];                      // <n>
    char target[STAGE_PATH_MAX];
    uint32_t card;                      // sdcard_generation() at stage_open() (#446)
    uint32_t hold;                      // the files hold while .new is open (files/holds.h)
} stage_t;

// The staging directory for `target` (absolute, resolved), or NULL if it isn't in a staged tree.
const char *stage_dir_for(const char *target);

// Step 1's start: make the staging directory if needed and open tmp/<n>.new for writing (write
// with fs_write(&s->f, ...)), all as `who`, which every later step of this stage uses too. A
// FatFs result: FR_OK, or why not (FR_INVALID_NAME: the target isn't in a staged tree). While
// .new is open the stage holds the files layer (files_hold(), so `sd unmount`, `sd format` and
// `sd check` refuse, #849): taken when it opens, given back when it closes, in stage_close(),
// stage_abort() or a commit, whatever the outcome. A stage that is opened must end in one of
// them (as its file handle must be closed anyway). The stage_t must not move while .new is
// open: the layer knows a handle by its address.
FRESULT stage_open(stage_t *s, const fs_cred_t *who, const char *target);

// Step 1's end without committing: close .new, for a caller that checks the complete file
// first (read it at stage_new_path()). Then stage_commit() or stage_abort(). On failure the
// staged file is removed.
FRESULT stage_close(stage_t *s);
void stage_new_path(const stage_t *s, char *out, size_t cap);

// A stage opened on a card that has since been pulled and mounted again (#446) touches no path
// afterwards: stage_close() and stage_commit() return FR_INVALID_OBJECT and stage_abort() deletes
// nothing, since the staging directory's names are another card's now (whatever was staged on the
// old card is the sweep's when it comes back).

// The rest: close .new (step 1's end) unless stage_close() did, then steps 2-5. The target's directory must exist. FR_OK
// once the new file is in place (a failure to delete .old or .dst afterwards is left for the
// sweep); otherwise the target is as it was and the staged files are removed (as far as a failed
// card allows: the sweep removes the rest).
FRESULT stage_commit(stage_t *s);

// stage_commit() for a new file only: FR_EXIST if the target exists by now (it is kept and the
// staged file removed), so a file made since the caller chose the name is never replaced (#556).
FRESULT stage_commit_new(stage_t *s);

// Give up: close and delete .new. The target is untouched.
void stage_abort(stage_t *s);

// The layout's directories (docs/design/fs-layout.md §2, §5), as `sd format` makes them on a new
// card: /sys/{log,man,tz,tmp}, /var/conf/{tls,mail,tmp}, /var/mail/_state, /var/lua/lib,
// /var/inbox and /var/tmp, made as `who`. Ones that exist are fine; a file where one goes is a
// failure (FR_EXIST: every stage into it would fail later, #555). FR_OK, or the first failure,
// with the path that failed copied into `where` (`cap` bytes, cut to fit; "" when nothing
// failed). STAGE_WHERE_MAX holds every path the layout makes.
#define STAGE_WHERE_MAX 32
FRESULT stage_make_layout(const fs_cred_t *who, char *where, size_t cap);

// At mount: settle and empty the three staging directories (the table in fs-layout.md §4), as
// `who` (the firmware's FS_SYSTEM: the sweep acts on what the records say, checked).
// `say` gets one line per thing worth logging (a replace finished or undone, a record ignored,
// a set left for sd check fix); NULL: nothing said. It is called with no layer call in progress
// (ext4.md §4.6 rule 8). Returns how many sets were left in place.
typedef void (*stage_say_fn)(const char *line, void *arg);
unsigned stage_sweep(const fs_cred_t *who, stage_say_fn say, void *arg);

#endif
