// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where packages are installed (docs/design/packages.md §4), and the step that puts one in place (§5). An area is
// the system's (/var/apps, /var/bin, /var/tab, /var/man, /var/lib, /var/include, and /sys/man for SOS's own pages) or a user's (~/apps, ~/bin, ~/tab). Through the
// file layer as whoever runs the command: tests/test_pkg_cmd.c, on the card in memory and over ext4, with a cut at every change.
//
// The working directories, in the area's `apps`, private to the installer:
//   .new     the package being unpacked, laid out as its archive. Never whole: thrown away.
//   .ready   .new, renamed once it is whole. From then on the install is finished, not undone.
//   .old     the version replaced, on its way out; without a .ready, a package removed, whose launchers and pages
//            may still be there.
//   .get     archives downloaded.
// So whatever a power cut leaves, its names say what to do, and pkgput does it before anything else is changed.

#ifndef SOS_PKGAREA_H
#define SOS_PKGAREA_H

#include <stdbool.h>
#include <stddef.h>

#include "files/walk.h"
#include "fs/fs.h"
#include "pkg/pkgfile.h"

#define PKGAREA_PATH 256            // a path in an area: the longest listed one fits behind .new/

typedef struct {
    const fs_cred_t *who;
    char top[48];                   // "/var" or "/home/<name>": apps/, bin/, tab/, man/, lib/ and include/ are in it
    bool pages;                     // manual pages, libraries and headers are installed: the system's area alone
} pkgarea_t;

void pkgarea_system(pkgarea_t *a, const fs_cred_t *who);
bool pkgarea_home(pkgarea_t *a, const fs_cred_t *who, const char *home);    // false: too long

// "<top>/<in><rest>", and "/sys/man/..." for an `in` of sys/man/. An empty path when it doesn't fit, which every call of the file layer refuses.
const char *pkgarea_path(const pkgarea_t *a, char out[PKGAREA_PATH], const char *in, const char *rest);

// Whether the file at `path`, listed in a PKG, goes into this area: all but pages, libraries and headers in a user's.
bool pkgarea_takes(const pkgarea_t *a, const char *path);
static inline bool pkg_path_outside(const char *path) {     // a launcher, a file for Tab, a page, a library or a header: not below apps/
    return path[0] != 'a';
}

// The file at `path`, whole, on the heap (HEAP_FILES, heap_release()), a NUL behind it. NULL with *err set:
// FS_INVAL if it is longer than `most`.
char *pkgarea_read(const fs_cred_t *who, const char *path, size_t most, size_t *len, fs_err_t *err);

// Whether pkgarea_read()'s `err` says that there is no PKG to be had there, now or later. Any other may pass, and
// what the PKG would have said must not be skipped for it.
bool pkgarea_none(fs_err_t err);

// The PKG of the package `name` installed here, read and checked. NULL with *why set, to NULL
// if there is none; *may_pass: it may be read another time.
char *pkgarea_pkg(const pkgarea_t *a, const char *name, size_t *len, pkg_t *p, const char **why, bool *may_pass);

// One `pkg` at a time changes an area: who has its .lock open to write, which is private, as a reader would hold it too. FS_BUSY: another
// has it. It is a file for good, and open only while its program runs: after a power cut nobody has it. With `make` apps/ is made; without
// it, FS_NOENT or FS_NOPATH: nothing is installed.
fs_err_t pkgarea_lock(const pkgarea_t *a, fs_file_t *f, bool make);
#define PKGAREA_BUSY "another pkg is changing what is installed there: try again when it is done"

// PKGPUT_BUSY: the library or header at `at` is being read, as a program starts or is compiled. The next step tries again; or give up with pkgput_give_up().
typedef enum { PKGPUT_MORE, PKGPUT_DONE, PKGPUT_FAILED, PKGPUT_BUSY } pkgput_result_t;

typedef struct {
    const pkgarea_t *area;
    int state;
    bool all;                       // .new and .get are thrown away too
    bool undone;                    // PKGPUT_FAILED: what was installed is as it was
    bool found;                     // there was a .ready to put in place
    bool removing;                  // there was a package in .old to finish removing
    bool walking;
    unsigned wipe;                  // which directory is being thrown away
    fs_err_t err;                   // PKGPUT_FAILED: why, and at what
    char at[PKGAREA_PATH];
    char name[PKG_NAME_MAX + 1];    // the package being put in place, or removed
    char *before, *after;           // the PKG replaced and the new one
    size_t before_len, after_len, file_at;
    walk_t walk;
    fs_stat_t st;                   // for one call at a time, the owner's own between the steps too
} pkgput_t;

// Finish or undo what the working directories say was begun, and throw them away: with `all`, .new and .get too.
// `p` is zeroed at first, and may be used again once it is done. pkgput_step() makes at most one change,
// but for a header: its directories too, and with the last one in them they go.
void pkgput_start(pkgput_t *p, const pkgarea_t *a, bool all);
pkgput_result_t pkgput_step(pkgput_t *p);
pkgput_result_t pkgput_give_up(pkgput_t *p);    // after PKGPUT_BUSY: it has FAILED; the next run goes on
void pkgput_stop(pkgput_t *p);      // gives back what it holds, wherever it is

#endif
