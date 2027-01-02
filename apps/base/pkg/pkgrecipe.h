// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An app's PKG.in: what its package is and which files go into it, as apps/pack.py reads it on a computer (its first
// lines have the format). Pure C, no allocation: tests/test_pkg.c, tests/fuzz/fuzz_pkg.c.
//
// Not as pack.py: a pattern has only '*' and '?'; `tree` is the C library's licences or refused, as any other tree is
// made by a build on a computer, and so are `lib` and `include`; there is no git to say which files are the app's, so whatever matches is taken; the
// name needn't be the directory's; tabs and '\r' are refused; and what is below has a most.

#ifndef SOS_PKGRECIPE_H
#define SOS_PKGRECIPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pkg/pkgfile.h"

#define PKGRECIPE_MAX   4096        // a PKG.in at most
#define PKGRECIPE_WORDS 64          // patterns in `files` and names in `not`, together
#define PKGRECIPE_PROGRAMS 5        // in `bin` at most
#define PKGRECIPE_HEAD  1024        // pkgrecipe_head()'s room: a longer PKG.in is refused

typedef enum {                      // PKG's own first, in the order they have there
    RECIPE_NAME, RECIPE_VERSION, RECIPE_ABOUT, RECIPE_NEEDS, RECIPE_BOARD,
    RECIPE_FILES, RECIPE_NOT, RECIPE_BIN, RECIPE_BUILD_NEEDS, RECIPE_TREE, RECIPE_SOURCE, RECIPE_SOURCE_WITH, RECIPE_KEYS,
} pkgrecipe_key_t;
#define RECIPE_OWN RECIPE_FILES     // how many of them are PKG's

typedef struct {
    const char *value[RECIPE_KEYS]; // in the text, which has to stay; NULL if it isn't there
    size_t len[RECIPE_KEYS];
    pkg_t pkg;                      // what PKG will say; files is 0
    char version[PKG_VERSION_TEXT]; // as it is written: the archive's name has it
    char program[PKGRECIPE_PROGRAMS][PKG_NAME_MAX + 1];     // `bin`: each a name to type, and the built program beside PKG.in
    unsigned programs;
    pkg_need_t build[PKG_NEEDS_MAX];    // `build-needs`: what has to be installed to build it, and only then
    uint8_t build_n;
    bool licences;                  // `tree`: the licences of what cc puts into a program
    uint32_t met[(PKGRECIPE_WORDS + 31) / 32];  // pkgrecipe_takes(): the patterns that a file had
    char head[PKGRECIPE_HEAD];      // pkgrecipe_read()'s own: too long for the stack
} pkgrecipe_t;

// Read the PKG.in `text`. NULL, or why it can't be used (static text), with *line the line it is in (0: none).
const char *pkgrecipe_read(const char *text, size_t len, pkgrecipe_t *r, unsigned *line);

// PKG's lines before its files, into out[PKGRECIPE_HEAD]: their length.
size_t pkgrecipe_head(const pkgrecipe_t *r, char *out);

// What becomes of the file `rel`, a path below PKG.in's directory. Call it for every one of them: it keeps count.
typedef enum {
    RECIPE_LEFT,                    // left out
    RECIPE_APP,                     // goes to apps/<name>/<rel>
    RECIPE_PLACE,                   // a launcher, a file for Tab, a page or a header: bin/, tab/, man/ or include/, as it is
} pkgrecipe_take_t;
pkgrecipe_take_t pkgrecipe_takes(pkgrecipe_t *r, const char *rel);

// After the last file: a pattern or name that no file had, in out[PKG_PATH_MAX + 1]. False if there is none.
bool pkgrecipe_unmet(const pkgrecipe_t *r, char *out);

#endif
