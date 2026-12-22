// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name (docs/design/run-by-name.md): the words that may be looked up, where
// they are looked for, and what a file's first line says it is. A first word that no command table
// knows is looked for as a file in the caller's `bin` directories; the first regular file found
// is read for its first line (`#!/sys/bin/lua` is Lua, no `#!` is a shell script), and the line
// becomes `lua <file> <words>` or `sh <file>`.
//
// Pure C over two callbacks: the card is behind byname_card_t (files/byname_fs.c implements it over
// the file layer, as the shell's user; the host tests fake it).

#ifndef SOS_BYNAME_H
#define SOS_BYNAME_H

#include <stdbool.h>
#include <stddef.h>

#include "core/cardpaths.h"

#define BYNAME_NAME_MAX 32          // bytes in a name
#define BYNAME_HEAD_MAX 64          // bytes a first line may have, its end of line not counted
#define BYNAME_READ_MAX (BYNAME_HEAD_MAX + 1)   // bytes read to learn it: one more, to see its end
#define BYNAME_SHOW_MAX 40          // bytes of an unknown interpreter's line shown
#define BYNAME_PATH_MAX 256         // a resolved path (the most `lua` takes)
#define BYNAME_MSG_MAX 160          // a refusal's words

// What a word turned out to be.
typedef enum {
    BYNAME_NOT,                     // no such script: the word is unknown, say so as before
    BYNAME_SH,                      // a shell script: run it as `sh <path>`
    BYNAME_LUA,                     // a Lua script: run it as `lua <path> <words>`
    BYNAME_REFUSED,                 // found, and refused: the message says why
} byname_kind_t;

// The directories a user's names are looked for in: their own `bin`, then the system's.
#define BYNAME_SYSTEM_DIR "/var/bin"
#define BYNAME_HOME_DIR "/home"
#define BYNAME_USER_BIN "bin"

// The interpreter a first line names, for the gate and for Tab: Lua's gate file itself, so
// `#!/sys/bin/lua` runs `lua <file>` and the gate is tested where every Lua start is tested
// (lua_host.c, docs/design/groups.md §5).
#define BYNAME_LUA_PATH CARD_GATE_LUA

// Is `word` a name that may be looked for: ASCII letters, digits, '-', '_' and '.', not starting
// with '-' or '.', 1 to BYNAME_NAME_MAX bytes. An option, a path, `.` and `..` are not.
bool byname_name_ok(const char *word);

// What the first `n` bytes of a file say (`n` <= BYNAME_READ_MAX; fewer than BYNAME_READ_MAX means
// the end of the file was read): BYNAME_LUA for a first line of `#!`, spaces or tabs,
// "/sys/bin/lua", spaces or tabs, an optional CR, and then LF or the end of the file; BYNAME_SH
// for a file that doesn't start with `#!`; BYNAME_REFUSED for any other `#!` line (options after
// the path, another interpreter, a line over BYNAME_HEAD_MAX bytes), with `shown` (`size` bytes) the
// first BYNAME_SHOW_MAX bytes after the `#!` and its blanks, up to the end of the line, any byte
// that isn't printable ASCII shown as '?'. `shown` is "" for the other two.
byname_kind_t byname_first_line(const char *head, size_t n, char *shown, size_t size);

// The card, for byname_find(). `ctx` is the caller's.
typedef struct {
    // Is `path` a regular file the caller's credential reaches? A directory, any other kind, a
    // missing name and a path that can't be reached are all false: the search goes on.
    bool (*is_file)(void *ctx, const char *path);
    // Up to `cap` bytes from the start of the file, as the caller: the count (fewer than `cap` at
    // the end of the file), or -1 with *why the file system's reason.
    int (*head)(void *ctx, const char *path, char *buf, size_t cap, const char **why);
    // `word` (it has a '/') made absolute against the working directory; false if it doesn't fit.
    bool (*resolve)(void *ctx, const char *word, char *path, size_t size);
} byname_card_t;

// Find what `word` names and what it is. `user` is the shell's user, whose `bin` is searched
// first, or NULL for root's shell and one with no user (/var/bin alone). `nwords` is the number of
// words after the name: a shell script takes none. A word with a '/' names a file, relative to the
// working directory; any other that passes byname_name_ok() is looked for in the directories,
// never the working directory, and the first regular file of that name wins whether or not it may
// run. `path` (`psize` bytes, BYNAME_PATH_MAX is enough) gets the file's absolute path for
// BYNAME_SH and BYNAME_LUA; `msg` (`msize` bytes) the reason for BYNAME_REFUSED.
byname_kind_t byname_find(const char *word, const char *user, int nwords, const byname_card_t *card,
                          void *ctx, char *path, size_t psize, char *msg, size_t msize);

#endif
