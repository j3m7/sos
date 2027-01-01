// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script or a program by its name (docs/design/run-by-name.md): the words that may be looked up, where
// they are looked for, and what a file's first line says it is. A first word that no command table
// knows is looked for as a file in the caller's `bin` directories; the first regular file found
// is read for its first bytes (a native program's magic, `#!/sys/bin/lua` for Lua, no `#!` for a shell
// script), and the line becomes `native <file> <words>`, `lua [-p | -s] [-m <size>] [-f] <file> <words>`, with
// the options of the first line, or `sh <file>`.
//
// Pure C over two callbacks: the card is behind byname_card_t (files/byname_fs.c implements it over
// the file layer, as the shell's user; the host tests fake it).

#ifndef SOS_BYNAME_H
#define SOS_BYNAME_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "core/cardpaths.h"
#include "script/script_opts.h"

#define BYNAME_NAME_MAX 32          // bytes in a name
#define BYNAME_HEAD_MAX 64          // bytes a first line may have, its end of line not counted
#define BYNAME_READ_MAX (BYNAME_HEAD_MAX + 1)   // bytes read to learn it: one more, to see its end
#define BYNAME_SHOW_MAX 40          // bytes of an unknown interpreter's line shown
#define BYNAME_PATH_MAX 256         // a resolved path (the most `lua` takes)
#define BYNAME_MSG_MAX 160          // a refusal's words
#define BYNAME_TAB_MAX 64           // names of a directory Tab and help look at: the most
#define BYNAME_SCAN_MAX 256         // entries of a directory read to find them (files.c's TAB_DIR_MAX)
#define BYNAME_TAB_LIMIT 16         // names Tab looks at in all, both directories: its work is bounded
#define BYNAME_WHICH_MAX (BYNAME_PATH_MAX + 128)    // `which`'s answer: a path and the longest verdict

// What a word turned out to be.
typedef enum {
    BYNAME_NOT,                     // no such script: the word is unknown, say so as before
    BYNAME_SH,                      // a shell script: run it as `sh <path>`
    BYNAME_LUA,                     // a Lua script: run it as `lua <path> <words>`
    BYNAME_NATIVE,                  // a native program: run it as `native <path> <words>`
    BYNAME_REFUSED,                 // found, and refused: the message says why
} byname_kind_t;

// The directories a user's names are looked for in: their own `bin`, then the system's.
#define BYNAME_SYSTEM_DIR "/var/bin"
#define BYNAME_HOME_DIR "/home"
#define BYNAME_USER_BIN "bin"

// The interpreter a first line names, for the gate and for Tab: Lua's gate file itself, so
// `#!/sys/bin/lua` runs `lua <file>` and the gate is tested where every Lua start is tested
// (script_host.c, docs/design/groups.md §5).
#define BYNAME_LUA_PATH CARD_GATE_LUA
#define NO_LUA "this image has no Lua"      // what everything that would start a script says in a build without it

// The package with the program `name`, if this firmware has no command of that name because it is a program on the card. Else NULL.
// A command on trial still has its built-in, which comes first, but for a build with SOS_FEATURE_PROGRAMS_ONLY. One more on trial: a
// line here with true, and `#if !SOS_HAVE_PROGRAMS_ONLY` around its entry in the command table and its lines in `help`. When the
// built-in goes, true becomes false and the #if goes. `man install` stays in the firmware: it writes /sys/man for any user.
static inline const char *byname_ported(const char *name) {
    static const struct {
        const char *name, *package;
        bool trial;
    } ported_commands[] = {
        {"tar", "tar", false}, {"unzip", "tar", false}, {"less", "base", false}, {"edit", "base", false}, {"man", "base", false},
        {"http", "http", false},
    };
    for (size_t i = 0; i < sizeof(ported_commands) / sizeof(ported_commands[0]); i++)
        if (!strcmp(name, ported_commands[i].name))
            return ported_commands[i].trial && !SOS_HAVE_PROGRAMS_ONLY ? NULL : ported_commands[i].package;
    return NULL;
}

#define BYNAME_NOW_PROGRAM "%s is a program now: sudo pkg install %s"   // the name, byname_package()

// The same where programs run: the name then starts the program. NULL on a Pico 2 W, where byname_left_out() says why there is none.
static inline const char *byname_package(const char *name) {
    return SOS_HAVE_NATIVE ? byname_ported(name) : NULL;
}

// What to say of the word `name`, which no command has, if it starts a language left out of the build or is a program that this board
// doesn't run. NULL: neither.
static inline const char *byname_left_out(const char *name) {
    if (!SOS_HAVE_LUA && !strcmp(name, "lua"))
        return NO_LUA;
    if (!SOS_HAVE_PYTHON && !strcmp(name, "python"))
        return "this image has no Python";
    if (!SOS_HAVE_NATIVE && byname_ported(name))
        return "only on a Pico Plus 2 W, as a program";
    return NULL;
}

// Are these words the program's, though the table has a command of that name: `man`, but for `man install`?
static inline bool byname_passed_on(int argc, char *const *argv) {
    return SOS_HAVE_NATIVE && argc > 0 && !strcmp(argv[0], "man") && (argc < 2 || strcmp(argv[1], "install"));
}

// What a native program's file starts with (native/load.c reads the rest). In a build without them too: such a file is
// never taken for a shell script. Nor is one in the format before ELF, which the loader refuses in plain words.
#define BYNAME_ELF_MAGIC "\177ELF"
#define BYNAME_OLD_MAGIC "YAFF"

// A command that no package may bring, whether or not this firmware has it: whoever types it means SOS's own, and mustn't get somebody's
// program one day because a firmware came without it.
bool byname_is_sos_only(const char *name);

// Is `word` a name that may be looked for: ASCII letters, digits, '-', '_' and '.', not starting
// with '-' or '.', 1 to BYNAME_NAME_MAX bytes. An option, a path, `.` and `..` are not.
static inline bool byname_name_ok(const char *word) {
    if (!word || !*word || *word == '-' || *word == '.')
        return false;
    size_t n = 0;
    for (const char *p = word; *p; p++, n++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok)
            return false;
    }
    return n <= BYNAME_NAME_MAX;
}

// Is `word` the whole path of a name in the system's directory, "/var/bin/<name>"? It means one file, whatever else is added anywhere, so
// a schedule's line may have it where a command stands.
static inline bool byname_is_system_path(const char *word) {
    const size_t n = sizeof(BYNAME_SYSTEM_DIR "/") - 1;
    return !strncmp(word, BYNAME_SYSTEM_DIR "/", n) && byname_name_ok(word + n);
}

// What the first `n` bytes of a file say (`n` <= BYNAME_READ_MAX; fewer than BYNAME_READ_MAX means
// the end of the file was read): BYNAME_NATIVE for either magic; BYNAME_LUA for a first line of `#!`, spaces or tabs,
// "/sys/bin/lua", `lua`'s options before a script (script_opts.h: -p or -s, -m <size>, -f) if any, between spaces
// or tabs, an optional CR, and then LF or the end of the file, with the options in *opts (NULL: not
// wanted; zeroed for the other kinds); BYNAME_SH for a file that doesn't start with `#!`;
// BYNAME_REFUSED for any other `#!` line (other or wrong options, another interpreter, a line over
// BYNAME_HEAD_MAX bytes), with `shown` (`size` bytes) the
// first BYNAME_SHOW_MAX bytes after the `#!` and its blanks, up to the end of the line, any byte
// that isn't printable ASCII shown as '?'. `shown` is "" for the other two.
byname_kind_t byname_first_line(const char *head, size_t n, script_opts_t *opts, char *shown,
                                size_t size);

// Does it take words after its name, and read a pipe? A shell script does neither.
static inline bool byname_is_app(byname_kind_t kind) {
    return kind == BYNAME_LUA || kind == BYNAME_NATIVE;
}

// The command that runs it: "lua", "native" or "sh".
static inline const char *byname_runner(byname_kind_t kind) {
    return kind == BYNAME_LUA ? "lua" : kind == BYNAME_NATIVE ? "native" : "sh";
}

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
    // The three below are for `which`, Tab and `help` (byname_which(), byname_names()); a card
    // that has none of them (NULL) offers nothing there.
    // The regular files of the directory `dir` whose names pass byname_name_ok() and start with
    // the `plen` bytes of `prefix`: at most `max` of them, in any order, each copied to a row of
    // `names`; the count. *more is set when a limit (BYNAME_SCAN_MAX entries read, `max` names
    // kept) stopped it short. A directory the caller can't list, or that isn't there: 0.
    size_t (*list)(void *ctx, const char *dir, const char *prefix, size_t plen,
                   char (*names)[BYNAME_NAME_MAX + 1], size_t max, bool *more);
    // May the file run as `kind` says (any but BYNAME_NOT and BYNAME_REFUSED): read and execute, for
    // the credential the run tests it with, as `sh`, `lua` and `native` do before they run it: the
    // caller's.
    bool (*may_exec)(void *ctx, const char *path, byname_kind_t kind);
    // NULL when the caller may start what runs a `kind` (its gate, docs/design/groups.md §5, tested with
    // the starter's credential; a shell script has none), else why not, in words for "not allowed: ..."
    // ("ls -l /sys/bin/lua").
    // `path`, for a native program, is a file that may_exec() says yes to: one that root installed needs no gate
    // (files/maystart.h). NULL: the gate alone, for every file of that kind.
    const char *(*gate)(void *ctx, byname_kind_t kind, const char *path);
} byname_card_t;

// Find what `word` names and what it is. `user` is the shell's user, whose `bin` is searched
// first, or NULL for root's shell and one with no user (/var/bin alone). `nwords` is the number of
// words after the name: a shell script takes none. A word with a '/' names a file, relative to the
// working directory; any other that passes byname_name_ok() is looked for in the directories,
// never the working directory, and the first regular file of that name wins whether or not it may
// run. `path` (`psize` bytes, BYNAME_PATH_MAX is enough) gets the file's absolute path for
// all kinds but the refusal, and *opts (NULL: not wanted) the first line's options for BYNAME_LUA;
// `msg` (`msize` bytes) the reason for BYNAME_REFUSED.
byname_kind_t byname_find(const char *word, const char *user, int nwords, const byname_card_t *card,
                          void *ctx, char *path, size_t psize, script_opts_t *opts, char *msg,
                          size_t msize);

// What `which` says of `word`, a word that no command table knows (the caller says "built-in" for
// those): the lookup of byname_find() for a caller with `user`'s bin (NULL: /var/bin alone), and
// the words that follow the name, as `out` (`size` bytes, BYNAME_WHICH_MAX is enough: a path and
// the longest verdict). The verdict is the reason a real run gives, in a run's order: the file is
// read, the gate (Lua's, native programs'), then the execute mark (for the credential it runs as):
//   "/var/bin/plot (lua)"     "/home/alice/bin/x (sh)"     "/var/bin/cc (native)"
//   "/home/c/bin/nox (not marked to run)"       found, but the caller may not execute it
//   "/var/bin/plot (lua, not allowed: ls -l /sys/bin/lua)"      Lua's gate refuses the caller
//   "/var/bin/p (unknown interpreter '/usr/bin/env lua')"       "/var/bin/p (can't be read: <why>)"
//   "not found"               no such file, no card, a word that can't be a name; also
//                             "path too long" for a word with '/'
// True when a file was found (whether or not it may run): false for "not found" and "path too long".
bool byname_which(const char *word, const char *user, const byname_card_t *card, void *ctx,
                  char *out, size_t size);

// The memory byname_names() works in: a directory's names and a path (2.4 KB: the caller's heap,
// not its stack).
typedef struct {
    char name[BYNAME_TAB_MAX][BYNAME_NAME_MAX + 1];
    char path[BYNAME_PATH_MAX];
} byname_scratch_t;

// Can `prefix` start a name (byname_name_ok()): ASCII letters, digits, '-', '_' and '.', not
// starting with '-' or '.', at most BYNAME_NAME_MAX bytes; "" does. Tab with a first word that
// isn't one asks nothing of the card.
bool byname_prefix_ok(const char *prefix);

// Called with a name the caller may run, and its kind.
typedef void (*byname_name_fn)(const char *name, byname_kind_t kind, void *arg);

// The names, in the lookup's order of directories (the caller's `bin`, then /var/bin) and by name
// within each, that start with `prefix` and that the caller may run: a regular file whose name
// passes byname_name_ok(), that the caller may execute, whose first bytes give it a kind (an unreadable
// file and an unknown interpreter are left out), and that the kind's gate lets the caller start. A name in the user's bin hides /var/bin's, runnable or not, as the lookup
// stops at the first regular file. At most BYNAME_TAB_MAX names of each directory are looked at,
// `prefix` matched first, so a large directory costs a bounded number of reads; with `limit` not 0,
// at most that many names in all (Tab uses BYNAME_TAB_LIMIT). *more says some limit stopped the
// listing (a directory's, the names' or `limit`). A `prefix` that can't start a name gives nothing,
// with no question to the card. Built-ins aren't excluded here (the caller knows its tables).
// Returns how many names were given.
size_t byname_names(const char *prefix, size_t limit, const char *user, const byname_card_t *card,
                    void *ctx, byname_scratch_t *s, byname_name_fn fn, void *arg, bool *more);


#endif
