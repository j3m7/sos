// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `progmem` says: the parts that programs share in memory, their size, and who uses them (docs/design/shared-code.md §10).
// Shared memory counts toward no program's -m and stands in no line of `ps`, so this is where it is seen. Everybody sees all
// parts and users by name, and the whole path of what lies in the system's places. Another path, in a home or in /root, is
// only for who started the program, and root.

#ifndef SOS_PROGMEM_TEXT_H
#define SOS_PROGMEM_TEXT_H

#include "core/codearea.h"
#include "core/codeuse.h"
#include "core/parts.h"

#define PROGMEM_LINE 192                  // the longest line, with its end

typedef struct {
    const char *user;                   // who started it
    const char *path;                   // the program's, as `ps` has it: maybe cut
    bool mine;                          // who asks may see its path, wherever it is
} progmem_who_t;

typedef enum { PROGMEM_SAME, PROGMEM_REPLACED, PROGMEM_GONE, PROGMEM_UNKNOWN } progmem_file_t;

// What the writer of copies has instead of a program's number (native/codecopy.c).
#define PROGMEM_WRITER 0u

// None of these may let the main loop run: a part could be gone after it, and its users too.
typedef struct {
    bool (*who)(void *arg, uint32_t id, progmem_who_t *w);        // false: no such program
    progmem_file_t (*file)(void *arg, const part_file_t *f);      // what its path has now
    void (*line)(void *arg, const char *line);                  // without a newline
    void *arg;
    bool (*in_flash)(const part_t *p);  // it runs from a copy in flash; NULL: nothing does
} progmem_ask_t;

void progmem_text(const progmem_ask_t *ask);

// The copies in flash, a line for each (shell/codecopy_cmd.c). `name` is anybody's text.
#define PROGMEM_COPIES "  SIZE  HASH      USED  COPY IN FLASH"
void progmem_copy(const codearea_copy_t *c, const char *name, char line[PROGMEM_LINE]);
void progmem_copies_sum(unsigned n, uint32_t bytes, char line[PROGMEM_LINE]);

// `progmem -v`: how much each was used. `l` NULL: it has a copy and no line, as it wasn't started, or (`lost`) as that isn't known any more.
// `c` NULL: no copy; else `goes` is codearea_goes().
#define PROGMEM_USE "STARTS  FLASH   LAST USED  GOES    SIZE  HASH      FILE"
void progmem_use(const codeuse_line_t *l, bool lost, const codearea_copy_t *c, unsigned goes, const char *name, uint32_t now_s,
                 char line[PROGMEM_LINE]);

#endif
