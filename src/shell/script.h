// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Shell scripts (#685): `sh <file>` runs a file of command lines, one after another, as if typed.
//
// - The whole file is checked before its first line runs (a job of its own, a few lines a pass):
//   its size (SCRIPT_SIZE_MAX), each line's length (SHELL_LINE_MAX), control characters, quotes,
//   a line ending in `&`, unknown commands, full-screen commands, `| more`, and on a shell that
//   isn't the console, commands and words flagged SHELL_ROOT (shell_sub_check()). An error names
//   the line, and nothing runs.
// - Blank lines and lines starting with `#` (a first `#!` line too) are skipped. A line starting
//   with `-` may fail without stopping the script (as in make).
// - The lines then run in order, each as an inner line of the job (shell.h, shell_sub_start()),
//   with the rights of the shell that runs the script: every command does its own checks as when
//   typed. The script stops at the first line that fails, saying which; `sh` itself then fails.
// - A line whose command asks a question, or wants the screen, stops the script: nothing typed
//   reaches it (behind the console's lock neither).
// - The file is streamed: each line is read with an open, a read and a close, so no file is held
//   between lines (an open reader blocks a writer in the layer's open-file table: an editor's
//   save). Each read checks that the file is the one checked (card, identity, size, date) and
//   each line is checked again before it runs: a file changed under the script stops it.
// - Scripts run scripts, SCRIPT_DEPTH_MAX deep at most (a script that runs itself stops there).
// - The script has its own working directory, the caller's when it starts: a `cd` in it doesn't
//   move the shell (nor, for `sh x &`, the prompt's).
// - Ctrl-C (or `kill` for `sh x &`) ends the running line, then the script, naming the line.
//
// Pure C over shell.h and a file reader (script_fs_t), so it is host tested; files.c gives the
// card's reader (files/script_fs.c) and the command.

#ifndef SOS_SCRIPT_H
#define SOS_SCRIPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

#define SCRIPT_SIZE_MAX (16 * 1024)     // bytes in a script
#define SCRIPT_DEPTH_MAX 4              // scripts running scripts
#define SCRIPT_PATH_MAX 256             // a resolved path
#define SCRIPT_CHECK_STEP 16            // lines checked in one pass

// Which file was read: two reads that see the same identity read the same file (a file saved
// again gets a new time, so the lines are checked again too), and a file given to
// another owner or marked differently is no longer the file that was allowed to run
// (docs/design/permissions.md §4). script.c's same_file() compares it.
typedef struct {
    uint32_t card;              // the card it was on (files_card())
    uint32_t ino, gen;          // fs_file_id(): the inode and generation
    uint32_t size;              // UINT32_MAX for any file of 4 GiB or more (#758)
    int64_t mtime;              // fs_stat()'s: seconds, and the nanoseconds with them
    uint32_t mtime_nsec;
    uint32_t owner;             // fs_stat()'s uid, and its gid << 16
    uint32_t mode;              // fs_stat()'s permission bits
} script_id_t;
_Static_assert(sizeof(script_id_t) == 40, "a new field? compare it in same_file(), script.c");

typedef struct {
    // Resolve `name` (as typed) against the shell's working directory into `path` (`size`
    // bytes) and mount the card. False after saying why (the message starts with "sh: ").
    bool (*resolve)(shell_t *sh, const char *name, char *path, size_t size);
    // Open `path` as `sh` (the shell the script runs in), read up to `len` bytes from `off`,
    // close: the bytes read (0 at the end), or -1 with *why. *id is the file as it was opened.
    int (*read_at)(const shell_t *sh, const char *path, uint32_t off, char *buf, size_t len,
                   script_id_t *id, const char **why);
} script_fs_t;

// `sh <file>`, reading through `fs`.
void script_command(shell_t *sh, int argc, char **argv, const script_fs_t *fs);

// The working directory of the i-th script running now (from 0; NULL past the last), in any
// shell, cron's runner and nested scripts included, and in *sh the shell it runs in. A script
// keeps its own `cd` apart from its shell's between steps, so `rm -r` asks here too (#784).
// Main loop only.
const char *script_cwd_nth(unsigned i, const shell_t **sh);
// The same for the lines of several parts that run as one job (`cd d && b &`; shell_core.c).
const char *list_cwd_nth(unsigned i, const shell_t **sh);

#endif
