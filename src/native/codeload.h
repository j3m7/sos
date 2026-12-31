// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A program in two parts on its way into memory (docs/design/shared-code.md §5): its code and constants into a piece of their
// own beside its arena, or not at all, when another program has the same ones in memory already. Its data always
// comes from the same reading of the file as its code. Core 0's main loop only; whichever core the program runs on.

#ifndef SOS_CODELOAD_H
#define SOS_CODELOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/parts.h"
#include "fs/fs.h"
#include "native/load.h"

#define CODELOAD_WAIT_US 2000000u       // so long a start waits for another one that loads the same; then it loads its own

// What a program has besides its arena. In its record, from codeload_begin() until codeload_give(). Zero: nothing.
typedef struct {
    part_ref_t part;                    // the code it shares
    void *own;                          // code that nobody else gets
    uint32_t bytes;                     // of that
} codeload_has_t;

// Its memory is given back and nothing of it runs any more (core1_place_beside()). Right at any time, and again.
void codeload_give(void *has);
static inline bool codeload_has(const codeload_has_t *has) { return has->part.part || has->own; }

typedef struct codeload codeload_t;     // while it is loaded

// The file is open, `code` bytes of it are its code, on a boundary of `align` (load_code()). Takes the memory for that if it is
// clear already that it needs some. NULL, or why not; then *c is NULL and nothing is held.
const char *codeload_begin(codeload_t **c, codeload_has_t *has, fs_file_t *f, const char *path, const uint8_t head[LOAD_HEAD],
                           const uint8_t more[LOAD_MORE], uint32_t code, uint32_t align);
// Where its code lies, or, as long as that isn't known, an address that is as good for load_layout_apart().
uint32_t codeload_at(const codeload_t *c);
// What the layout was made from, for making it again.
void codeload_heads(const codeload_t *c, uint8_t head[LOAD_HEAD], uint8_t more[LOAD_MORE]);
// It has its number in `ps`: from now on others can wait for it.
void codeload_go(codeload_t *c, uint32_t id);

typedef enum {
    CODELOAD_MORE,                      // call it again, now or in the next pass
    CODELOAD_LATER,                     // nothing to do until *due, or another start is done, or the memory is clear
    CODELOAD_DONE,                      // all is in its place, and codeload_at() is right
    CODELOAD_FAILED,                    // *why
} codeload_step_t;

// One step: at most `room` bytes of the file, which go through `buf`. `l` is the layout made with codeload_at() before the first
// step. `cleared`: the arena is, and may be written.
codeload_step_t codeload_step(codeload_t *c, const load_t *l, uint8_t *buf, uint32_t room, bool cleared, uint64_t now, uint64_t *due,
                              const char **why);
// It is loaded, or won't be. What it has stays, for codeload_give(). Nothing for NULL.
void codeload_end(codeload_t *c);

// "1.6 MB", "120 KB"
const char *native_size_said(size_t n, char *to, size_t cap);

#endif
