// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `make [-n] [-B] [-f <file>] [NAME=value] [<target>...]`: runs the lines of a Makefile (makefile.h)
// that bring a file up to date, and no others.
//
// - A target is made when it isn't there, when a file it is made from is newer, or when one of those
//   was made in this run. Times are the card's (fs_time_t). A file whose recipe ran counts as
//   made anew when its time is the moment the recipe began, or later. With the clock not set nothing
//   is made without -B, as no time says anything then.
// - It runs on core 0 as a shell job: the graph is walked a few files a pass, and each recipe line
//   runs as an inner line of the job (shell.h, shell_sub_start()), as a script's lines do
//   (shell/script.h), with the rights of the shell. So a recipe can start a program on core 1, which
//   runs one at a time: there is no -j.
// - Each line starts in the directory make was started in. `@` before it: not shown; `-`: it may fail.
//   A whole recipe is looked at before its first line runs.
// - It stops at the first line that fails. The target is then removed if the recipe had touched it:
//   half a file would look finished the next time. Ctrl-C does the same, but a program on core 1
//   ends a moment after its shell is told so: make_poll() removes the file then, and a `make` that
//   starts meanwhile waits for it.
// - It stops when the card is changed under it.
// - A recipe can't run `make`.
//
// Pure C over shell.h and make_fs_t: host tested. make_fs.c is the card's side and the command.

#ifndef SOS_MAKE_H
#define SOS_MAKE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs_types.h"
#include "shell/shell.h"

typedef struct {
    bool exists, is_file;
    uint32_t ino, gen;
    uint64_t size;
    fs_time_t mtime;
} make_stat_t;

typedef enum { MAKE_GONE, MAKE_BUSY, MAKE_KEPT } make_rm_t;

typedef struct {
    // The card mounted now, another number for another one; 0: none.
    uint32_t (*card)(void);
    // The card, mounted; false after saying why ("make: ...").
    bool (*mount)(shell_t *sh);
    const void *(*who)(const shell_t *sh);      // for the calls below; good after the shell is gone
    bool (*resolve)(const char *cwd, const char *name, char *path, size_t size);
    // NULL, or why not. A file that isn't there is no failure: exists is false.
    const char *(*look)(const void *who, const char *path, make_stat_t *st);
    // The whole file in *text (heap_release(HEAP_SHELL)), a byte of room after it. NULL, or why not.
    const char *(*load)(const void *who, const char *path, size_t max, char **text, size_t *len);
    // A root shell is told when others can change the file; true: it was.
    bool (*warn)(shell_t *sh, const char *path);
    make_rm_t (*remove)(const void *who, const char *path, const char **why);
    bool (*now)(fs_time_t *t);                  // the clock files are dated with; false: it isn't set
    bool (*stopping)(void);                     // a program nobody waits for hasn't ended yet
    uint64_t (*us)(void);
    void (*note)(const char *path, const char *why);    // the log: removed (NULL), or why not
} make_fs_t;

void make_command(shell_t *sh, int argc, char **argv, const make_fs_t *fs);

// Removes what a stopped run left half-written, once its program has ended. Each pass of the main loop.
void make_poll(void);

// The directories running makes work in, as script_cwd_nth() (shell/script.h).
const char *make_cwd_nth(unsigned i, const shell_t **sh);

#endif
