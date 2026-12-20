// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Owners and modes on the card (docs/design/permissions.md §3, §10): `chmod` and `chown` as shell
// jobs over the tree walker (walk.h), the mode's parser, and the text `ls -l` shows. Until
// permissions.md §15 step 7 modes are stored and shown but not tested: `ls -l` and `chmod` end
// with MODES_NOT_CHECKED.

#ifndef SOS_MODES_H
#define SOS_MODES_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs.h"
#include "shell/shell.h"

// The line `ls -l` and `chmod` end with until the test is on (permissions.md §15).
#define MODES_NOT_CHECKED "(modes are stored, not yet checked)"

// The commands, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t modes_commands[];

// Whether `spec` is a mode chmod takes: octal of up to four digits (no set-uid or set-gid bit),
// or symbolic clauses joined by ',': [ugoa]* then one or more of [+-=] each with [rwxXt]*. NULL
// when it is; else why not.
const char *modes_check(const char *spec);

// `spec` (modes_check() passed it) applied to `old`, the mode of a directory (`dir`) or a file. A
// symbolic clause without u, g, o or a changes no bit of FS_UMASK, as in Unix: `+w` is `u+w`. X
// is execute for a directory, or for a file that has an execute bit already. The set-uid and
// set-gid bits are kept as they were (shown, never set); fs_set_mode() drops them.
unsigned modes_apply(const char *spec, unsigned old, bool dir);

// The ten characters of `ls -l` ("drwxr-xr-x", a NUL after): the kind, then the three classes;
// 's' or 'S' for a set-uid or set-gid bit (a card from a computer), 't' or 'T' for sticky.
static inline void modes_text(unsigned mode, unsigned kind, char out[11]) {
    out[0] = kind == FS_KIND_DIR ? 'd' : kind == FS_KIND_LINK ? 'l' : kind == FS_KIND_FILE ? '-'
                                                                                          : '?';
    static const char rwx[] = "rwx";
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0400u >> i)) ? rwx[i % 3] : '-';
    if (mode & 04000)
        out[3] = out[3] == 'x' ? 's' : 'S';
    if (mode & 02000)
        out[6] = out[6] == 'x' ? 's' : 'S';
    if (mode & 01000)
        out[9] = out[9] == 'x' ? 't' : 'T';
    out[10] = '\0';
}

#endif
