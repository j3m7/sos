// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A Makefile read into rules and variables, for `make` (make.h).
//
// What is read is a part of GNU make's language, and means there what it means here (the tests run
// both: tests/test_make.c). Whatever else GNU make knows is an error that names the line, never
// something passed over:
// - `target...: file...` with recipe lines after it, each starting with a tab; one-`%` pattern
//   rules (`%.o: %.c`); `.PHONY`.
//   Two pattern rules in a row (a.o from a.c from a.y) are refused, and so is a rule for the Makefile itself.
// - `NAME = value` (expanded where it is used) and `NAME := value` (at once); NAME=value given on
//   the command line beats both. `CC` is cc until it is set; any other unset name is an error.
// - `$(NAME)`, `${NAME}`, `$X`, `$(NAME:.c=.o)`, `$$`; in recipes `$@`, `$<`, `$^`.
// - `#` comments and `\` at a line's end.
// - `-include file...`: the files `cc -MD` writes, read where the line stands; one that isn't there is passed over.
//   They may hold only rules without a recipe. A rule that makes one is refused: GNU make would run it and begin anew.
//
// Pure C over an arena of its own (HEAP_SHELL, bulk): host tested.

#ifndef SOS_MAKEFILE_H
#define SOS_MAKEFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs_types.h"

#define MK_TEXT_MAX (64u * 1024)        // bytes in a Makefile
#define MK_EXPAND_MAX (32u * 1024)      // bytes a value or a line may expand to
#define MK_ARENA_MAX (512u * 1024)      // all that is kept of it
#define MK_NAME_MAX 255                 // bytes in a file's name
#define MK_DEPTH_MAX 16                 // variables in variables
#define MK_WHY_MAX 160

typedef struct mk_file mk_file_t;

typedef struct mk_dep {
    struct mk_dep *next;
    mk_file_t *file;
} mk_dep_t;

typedef struct mk_line {                // a recipe's line, as written
    struct mk_line *next;
    const char *text;
    unsigned line;
} mk_line_t;

// A file the Makefile names, or a rule leads to. The first part is the Makefile's, the second
// the run's (make.c).
struct mk_file {
    mk_file_t *hash_next;
    uint32_t hash;
    const char *name;
    mk_dep_t *deps;                     // what it is made from, in $^'s order
    mk_dep_t *deps_last;                // ... while the Makefile is read
    mk_line_t *recipe;
    unsigned line;                      // its recipe's rule, or its first rule
    const char *from;                   // ... in this included file; NULL: in the Makefile
    bool target;                        // a rule makes it
    bool has_recipe;                    // ... with a recipe, which may be empty
    bool phony;
    bool seen;                          // ... in the look for a rule that makes an included file (make.c)
    bool mentioned;                     // the Makefile names it, as a target or as what one is made from
    unsigned mark;                      // the last `$^` that had it

    uint8_t state;
    bool looked, exists, is_file, changed;
    uint32_t ino, gen;
    uint64_t size;
    fs_time_t mtime;
    mk_dep_t *at;                       // the next one of deps to look at
    mk_file_t *parent;                  // whose dependency led here
};

typedef struct mk_name {
    struct mk_name *next;
    const char *text;
} mk_name_t;

typedef struct mk_pattern {             // `%.o: %.c`
    struct mk_pattern *next;
    const char *target;
    mk_name_t *deps;
    mk_line_t *recipe;
    unsigned line;
} mk_pattern_t;

typedef struct mk mk_t;

mk_t *mk_new(void);                     // NULL: out of memory
void mk_free(mk_t *mk);

// All of these: false after an error, which mk_why() words and mk_why_line() places (0: nowhere).
// `NAME=value` from the command line, before the Makefile is read.
bool mk_set(mk_t *mk, const char *assignment);
// The Makefile's text, with a byte of room after it: cut up in place, and needed until mk_read() is done.
bool mk_text(mk_t *mk, char *text, size_t len);
// Reads on for a few lines; *done when all of it is read. After each call the caller looks at mk_wants().
bool mk_read(mk_t *mk, bool *done);
// The file an `-include` wants next, or NULL. mk_include() gives its text, as mk_text() has it (NULL: it isn't there);
// that is needed until mk_from() is NULL again.
const char *mk_wants(const mk_t *mk);
bool mk_include(mk_t *mk, char *text, size_t len);
const char *mk_from(const mk_t *mk);    // the included file being read, or NULL
const mk_name_t *mk_included(const mk_t *mk);   // all that were named, there or not
// What has been done so far, in bytes read or written, with a variable or a step through a list as some bytes more:
// a caller's measure of how much to do in one pass. It wraps.
unsigned mk_work(const mk_t *mk);
void mk_worked(mk_t *mk, size_t n);     // the caller's own steps
#define MK_WORK_NODE 16u                // a step through a list
#define MK_WORK_STEP (256u * 1024)      // a pass does about this much
#define MK_WORK_LINE (4u * 1024 * 1024) // one line is expanded with at most this
#define MK_WORK_RULE (12u * 1024 * 1024)    // ... and a rule recorded: each target with each file
// `text`, a recipe's line at `line`, for `f`, with the variables as they are at the Makefile's end. The
// result is the mk's, until the next call that expands.
char *mk_expand_line(mk_t *mk, const mk_file_t *f, const mk_line_t *l);
const char *mk_why(const mk_t *mk);
unsigned mk_why_line(const mk_t *mk);

// The file `name` ("./" before it dropped), made if it isn't known yet; NULL: out of memory.
mk_file_t *mk_file(mk_t *mk, const char *name);
mk_file_t *mk_find(mk_t *mk, const char *name);
mk_file_t *mk_first(const mk_t *mk);    // the first target, or NULL
const mk_pattern_t *mk_patterns(const mk_t *mk);
// Does `p` make `name`? 0, or the length of what the % stands for, the directory a pattern without a '/'
// leaves out included: the choice between two patterns goes by it.
size_t mk_stem(mk_t *mk, const mk_pattern_t *p, const char *name);
// The dependency `dep` of `p` for the target `name`, into `out`; false if it is too long.
bool mk_dep_name(const mk_pattern_t *p, const mk_name_t *dep, const char *name, char *out, size_t size);
// `f` is made by `p`: its recipe, and its dependencies before those `f` has.
bool mk_apply(mk_t *mk, const mk_pattern_t *p, mk_file_t *f);

// A recipe's line, expanded, as SOS's shell is to have it, in place: `\` and a line's end inside it
// removed. NULL, or why SOS's shell would take it for something else than /bin/sh does.
const char *mk_shell_line(char *text);

#endif
