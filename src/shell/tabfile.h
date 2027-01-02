// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What Tab offers after a program's name, as a small file beside the program says it (docs/design/program-tab.md):
// /var/tab/<program> for one in /var/bin. A line has the words typed so far, a colon and what may follow:
//
//     # pkg
//     : install list key
//     install: -f {file}
//     key: add! new
//
// Pure C, no allocation. Anyone may have written the text, so what can't be read is passed over.

#ifndef SOS_TABFILE_H
#define SOS_TABFILE_H

#include <stdbool.h>
#include <stddef.h>

#define TABFILE_MAX 2048            // bytes of a file: a longer one counts as none
#define TABFILE_WORD_MAX 64         // bytes of a word
#define TABFILE_DIR_MAX 128         // bytes of a folder's path
#define TABFILE_DIRS 4              // folders of a line that are listed: the later ones are passed over

typedef enum {
    TABFILE_WORD,                   // `text` itself
    TABFILE_FILES,                  // {file}: file names, as after `cat`
    TABFILE_NAMES,                  // {<folder>/*<ending>}: the files of the folder `text`, without `ending`
} tabfile_kind_t;

typedef struct {
    tabfile_kind_t kind;
    bool root;                      // a word with '!': only for root
    bool nospace;                   // a word with '+': nothing behind it, not a space
    char text[TABFILE_DIR_MAX + 1];
    char ending[TABFILE_WORD_MAX + 1];
} tabfile_offer_t;

typedef struct {
    const char *at, *end;           // what is left of a line's offers
    bool beyond;                    // more words were typed than the line has: only its {file} counts now
} tabfile_line_t;

// The line for the `n` words typed after the program's name: of those whose words are the first ones typed, the one with the
// most; of two alike the first. Words that start with '-' don't count. False if there is none.
bool tabfile_find(const char *text, size_t len, char *const *words, int n, tabfile_line_t *line);

// The line's next offer; false after the last. `uid` stands for %uid in a folder's path. Passed over: a form in braces that
// isn't known, a word or path that is too long, and a byte that isn't printable ASCII.
bool tabfile_next(tabfile_line_t *line, unsigned uid, tabfile_offer_t *offer);

// Where the file for the program at `path` is, in place: ".../bin/<name>" becomes ".../tab/<name>". False for any other path.
bool tabfile_path(char *path);

#endif
