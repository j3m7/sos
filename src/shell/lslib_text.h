// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `lslib` says: the parts that programs share in memory, their size, and who uses them (docs/design/shared-code.md §10).
// Shared memory counts toward no program's -m and stands in no line of `ps`, so this is where it is seen. Everybody sees all
// parts and users by name, and the whole path of what lies in the system's places. Another path, in a home or in /root, is
// only for who started the program, and root.

#ifndef SOS_LSLIB_TEXT_H
#define SOS_LSLIB_TEXT_H

#include "core/codearea.h"
#include "core/parts.h"

#define LSLIB_LINE 192                  // the longest line, with its end

typedef struct {
    const char *user;                   // who started it
    const char *path;                   // the program's, as `ps` has it: maybe cut
    bool mine;                          // who asks may see its path, wherever it is
} lslib_who_t;

typedef enum { LSLIB_SAME, LSLIB_REPLACED, LSLIB_GONE, LSLIB_UNKNOWN } lslib_file_t;

// What the writer of copies has instead of a program's number (native/codecopy.c).
#define LSLIB_WRITER 0u

// None of these may let the main loop run: a part could be gone after it, and its users too.
typedef struct {
    bool (*who)(void *arg, uint32_t id, lslib_who_t *w);        // false: no such program
    lslib_file_t (*file)(void *arg, const part_file_t *f);      // what its path has now
    void (*line)(void *arg, const char *line);                  // without a newline
    void *arg;
    bool (*in_flash)(const part_t *p);  // it runs from a copy in flash; NULL: nothing does
} lslib_ask_t;

void lslib_text(const lslib_ask_t *ask);

// The copies in flash, a line for each (shell/codecopy_cmd.c). `name` is anybody's text.
#define LSLIB_COPIES "  SIZE  HASH      USED  COPY IN FLASH"
void lslib_copy(const codearea_copy_t *c, const char *name, char line[LSLIB_LINE]);
void lslib_copies_sum(unsigned n, uint32_t bytes, char line[LSLIB_LINE]);

#endif
