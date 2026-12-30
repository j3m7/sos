// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_GLOBEXP_H
#define SOS_GLOBEXP_H

// The shell's pattern expansion (docs/design/globbing.md §3, §4.3): a split line's patterns
// replaced by the names that match them, read through a directory reader (glob_fs_t). Pure C
// but for the heap: the reader is the files layer's (src/files/glob_fs.c) on the board and a
// fake in the host tests, so the whole of it is tested through the real line runner.

#include "shell/glob.h"
#include "shell/words.h"

#include <stdbool.h>

#define GLOB_SCAN_MAX 1024      // directory entries read for one line (§6)
#define GLOB_WORDS_MAX 256      // words in a line after expansion, operators included (§6)
#define GLOB_BYTES_MAX 8192     // bytes of expanded names for one line (§6)

// What a word of the line is to the expander (§3.1).
enum {
    GLOB_ROLE_NONE,             // never expanded: a command line kept for later (SHELL_KEEPS)
    // A word of a command that isn't a file command (`echo *`, a filter's). What can't be read or doesn't
    // fit leaves it as typed, and the line runs.
    GLOB_ROLE_TEXT,             // matched on a card that is mounted; none is mounted for it
    GLOB_ROLE_ARG,              // a program's, a script's or a command's name: a card is looked for, quietly
    // A file command's (SHELL_GLOB): from here on, what can't be read or doesn't fit refuses the line.
    GLOB_ROLE_MANY,             // any number of matches
    // Words that name one file: several matches refuse the line ("ambiguous <noun>: ...").
    GLOB_ROLE_REDIRECT,         // `> <path>`, `>> <path>`, `| tee [-a] <path>`
    GLOB_ROLE_ARCHIVE,          // tar's archive word: the word after a mode word with f
    GLOB_ROLE_DIRECTORY,        // tar's -C <dir>
    GLOB_ROLE_DEST,             // the last path word of a SHELL_GLOB_DEST command (cp, mv)
};

// What the line runner knows of a command name: its table flags (SHELL_GLOB, shell.h) with
// GLOBEXP_KNOWN, or GLOBEXP_STAGE for a filter stage (grep, head, tail, wc, tee, more) after a pipe.
// 0 for a name it doesn't know: a program or a script, if anything.
#define GLOBEXP_STAGE 0x80000000u
#define GLOBEXP_KNOWN 0x40000000u
typedef unsigned (*globexp_what_fn)(void *ctx, const char *name, bool after_pipe);

// The roles of the commands' own names alone, in role[0 .. w->n): the first match is the command, the rest are
// its first words. Before globexp_roles(), which goes by the command that will run. Not a name that is a
// command as it stands (`?`). False when no name is a pattern.
bool globexp_names(const words_t *w, globexp_what_fn what, void *ctx, unsigned char *role);

// Each word's role, in role[0 .. w->n), but for the commands' names.
void globexp_roles(const words_t *w, globexp_what_fn what, void *ctx, unsigned char *role);

// The highest role a pattern (a word marked WORD_GLOB) of the line has. GLOB_ROLE_NONE: the line is run as
// it is, nothing is read and nothing allocated.
unsigned globexp_need(const words_t *w, const unsigned char *role);

// What opening a directory gave.
typedef enum {
    GLOB_OPEN_OK,
    GLOB_OPEN_NONE,             // no such directory (or not one): no matches from it (§3.4)
    GLOB_OPEN_FAILED,           // it couldn't be read: the line is refused, fs->why says why
} glob_open_t;

// A directory reader. Paths are as typed: relative to the working directory ("" is it), or
// absolute. A failure to read refuses the line, never a partial list: a command that deletes
// mustn't get one (§3.4).
typedef struct glob_fs {
    glob_open_t (*open)(struct glob_fs *fs, const char *path);
    // The next entry's name (valid until the next call) and whether it is a directory; NULL at
    // the end, or with fs->why set when the read failed.
    const char *(*next)(struct glob_fs *fs, bool *dir);
    void (*close)(struct glob_fs *fs);
    const char *why;            // why a read failed: set by open and next
} glob_fs_t;

// Expand the patterns of w's words that role[] lets expand (§3.2-§3.4). On success w->v and
// w->kind point into *block (or are untouched, *block NULL, when nothing matched anything), and
// w->cap leaves the three words fileform_rewrite() needs. The block is heap_release()d
// (HEAP_EDIT) when the line's words are done with. It starts with a pointer, NULL, that is the
// line runner's: the block the words were in before, released with it. Returns NULL, or why the
// line can't run (a static text, valid until the next call), with nothing allocated.
const char *globexp_run(words_t *w, const unsigned char *role, glob_fs_t *fs, void **block);

#endif
