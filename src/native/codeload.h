// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A program in two parts, or a library, on its way into memory (docs/design/shared-code.md §5): its code and constants into a piece of their
// own beside the program's arena, or not at all, when another program has the same ones in memory already. Its data always
// comes from the same reading of the file as its code. Core 0's main loop only; whichever core the program runs on.

#ifndef SOS_CODELOAD_H
#define SOS_CODELOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/parts.h"
#include "fs/fs.h"
#include "native/load_lib.h"

#define CODELOAD_WAIT_US 2000000u       // so long a start waits for another one that loads the same; then it loads its own

// What a program has besides its arena. In its record, from codeload_begin() until codeload_give(). Zero: nothing.
typedef struct {
    part_ref_t part;                    // the code it shares
    void *own;                          // code that nobody else gets
    uint32_t bytes;                     // of that
    uint32_t at;                        // where in it the code begins
} codeload_has_t;

// Its memory is given back and nothing of it runs any more (core1_place_beside()). Right at any time, and again.
void codeload_give(void *has);
static inline bool codeload_has(const codeload_has_t *has) { return has->part.part || has->own; }

typedef struct codeload codeload_t;     // while it is loaded

// What a file's layout is made from.
typedef struct {
    uint8_t head[LOAD_HEAD];
    uint8_t more[LOAD_LIB_MORE];        // of a program LOAD_MORE
} codeload_heads_t;

// The file is open, `code` bytes of it are its code, on a boundary of `align` (load_code()). Takes the memory for that if it is
// clear already that it needs some. NULL, or why not; then *c is NULL and nothing is held.
// `lib`: it is a library, `who` opened it, and it has to be root's alone. While its code is in memory SOS keeps the file open, and a
// later start that finds the same file, unchanged, needn't read it (shared-code.md §5).
const char *codeload_begin(codeload_t **c, codeload_has_t *has, fs_file_t *f, const char *path, const codeload_heads_t *heads, uint32_t code,
                           uint32_t align, bool lib, const fs_cred_t *who);
// Where its code lies, or, as long as that isn't known, an address that is as good for load_layout_apart().
uint32_t codeload_at(const codeload_t *c);
// What the layout was made from, for making it again.
const codeload_heads_t *codeload_heads(const codeload_t *c);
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
