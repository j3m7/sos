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
// - SOS's shell runs each line of a recipe (os_line()), with the rights of who started make. One at a time: there is no -j.
// - Each line starts in the directory make was started in. `@` before it: not shown; `-`: it may fail.
//   A whole recipe is looked at before its first line runs.
// - It stops at the first line that fails. The target is then removed if the recipe had touched it:
//   half a file would look finished the next time. Ctrl-C does the same.
// - It stops when the card is changed under it.
// - A recipe can't run `make`: SOS refuses it a line.
//
// make.c is the walk, over what is below: sos.c has it for a board, tests/test_make.c for this PC.

#ifndef SOS_MAKE_H
#define SOS_MAKE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs_types.h"

#define PATH_MOST 1024u                 // a path's bytes, with its zero
#define LINE_MOST 256u                  // a command line's, without (sos_run_t)

typedef struct {
    bool exists, is_file;
    uint32_t ino, gen;
    uint64_t size;
    fs_time_t mtime;
} make_stat_t;

typedef enum { MAKE_GONE, MAKE_BUSY, MAKE_KEPT } make_rm_t;

typedef enum {
    LINE_DONE, LINE_FAILED,
    LINE_BAD,                           // not begun: *why
    LINE_ENDED,                         // it did what no line may: *why
    LINE_STOPPED,                       // Ctrl-C, or the end of the session: no other line runs, and make is to end soon
} make_line_t;

int make_main(int argc, char **argv);   // the exit status

// Paths are absolute. Reasons are good until the next call.
const char *os_cwd(void);               // where make was started; NULL: its path is too long
uint32_t os_card(void);                 // the card mounted now, another number for another one; 0: none
// NULL, or why not. A file that isn't there is no failure: exists is false.
const char *os_look(const char *path, make_stat_t *st);
// The whole file in *text (free()), a byte of room after it. NULL, or why not: for root also that someone else can change the
// file, with what to do about it.
const char *os_load(const char *path, size_t max, char **text, size_t *len);
make_rm_t os_remove(const char *path, const char **why);
bool os_now(fs_time_t *t);              // the clock files are dated with; false: it isn't set
uint64_t os_us(void);                   // since the start
void os_wait(uint32_t us);
bool os_left(void);                      // the person has gone on without make (Ctrl-C), which has a few seconds more
const char *os_may_run(void);           // NULL, or why SOS runs no line for this make
make_line_t os_line(const char *line, const char **why);
void os_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void os_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void os_complain(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool os_said(void);                     // what was said is out; false: it can't be written

#endif
