// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The copies of programs' and libraries' code in flash (core/codearea.h), as a launch sees them: which one a file may run from.
// A copy is only ever a proposal: native/codeload.c compares all of it with the file it reads, at each launch that nobody else's
// code serves. Core 0's main loop only, whichever core the program runs on: the list of copies belongs to it, as core/parts.h does.
//
// Built with SOS_CODE_IN_FLASH only. Without it nothing of this is in the image.

#ifndef SOS_CODECOPY_H
#define SOS_CODECOPY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/codearea.h"
#include "core/codeuse.h"
#include "core/parts.h"
#include "fs/fs.h"

#ifdef SOS_CODE_IN_FLASH
#define CODECOPY 1
#else
#define CODECOPY 0
#endif

#if CODECOPY
// The copy to compare an open file with that root alone can change: of `len` bytes, `code` of them its code, which is to lie `at`
// bytes into a way of the cache. `key`: what it goes by in the list of shared code, if that is known before it is read (a library's);
// else the one the same file had at its last launch is taken, or for one not seen yet the newest that fits. NULL: none.
// It is in use from here on, until codecopy_unuse().
codearea_copy_t *codecopy_take(const fs_stat_t *st, uint32_t code, uint32_t at, const uint8_t *key);
void codecopy_unuse(codearea_copy_t *c);
// Where a program finds its code.
uint32_t codecopy_at(const codearea_copy_t *c);
// At each start, and before and after a copy is compared: the window is right from here on, and how often it was lost so far. If that
// has changed meanwhile, the comparison says nothing.
uint32_t codecopy_lost(void);
// It has its file's key and other bytes: no launch takes it any more.
void codecopy_damaged(codearea_copy_t *c);
// What this file's code goes by, for its next launch. A wrong memory costs a second reading of the file, and nothing else.
void codecopy_remember(const fs_stat_t *st, const uint8_t key[CODEAREA_HASH]);

// --- writing them, in the background ---
// One at a time, a sector a second, from the code's place in PSRAM: the writer is a user of that part meanwhile, so a program that is
// over at once is copied too. Once the copy is there, starts from then on get it, and the PSRAM is free when the last one that had the
// code there is over.

// A start has loaded code that others may have: there may be something to copy.
void codecopy_made(void);
// Root's switch, a setting (`progmem flash off`): nothing is copied, and no start gets a copy; what is in flash stays there. Also off: the
// setting is stored and can't be read, as somebody may have turned it off so that no code can be read there.
bool codecopy_off(void);
// It was changed. Off: a copy being written is given up, and what runs from flash goes on, for itself. So does a start that has its code
// by then; one that is still comparing gets none from flash. On: what runs is looked at, without another start.
void codecopy_switched(void);
// Each pass of the main loop.
void codecopy_poll(void);
// Nothing is written until it is told otherwise: while new firmware is installed. (During its trial neither, without being told.)
void codecopy_rest(bool rest);
// PSRAM is short: the writer gives up if `n` bytes fit then, and only then, as what it has written so far is lost. True: it did, try
// again. core/heaptag.c asks.
bool codecopy_give_way(size_t n);

// --- for `progmem` (shell/codecopy_cmd.h) ---
bool codecopy_runs(const part_t *p);    // this code runs from a copy
// Before a start takes memory, so that what is kept for good doesn't lie behind it. False: no memory, and starts aren't counted.
bool codecopy_counts(void);
// A program has its code and its libraries: each of them was started, once. And it is over, for each that was.
void codecopy_started(const part_t *p);
void codecopy_ended(const part_t *p);
// Since the boot. NULL: nothing was started, or there was no memory for it.
const codeuse_t *codecopy_use(void);
// The area, looked for now if nobody did. NULL: no memory for that.
codearea_t *codecopy_look(void);
// Root empties it, in the background: codearea_emptying() until it is done. Copies in use go when their programs end, and no start gets
// one any more. NULL, or why not now.
const char *codecopy_empty(void);

// All of this is forgotten, and looked for again at the next launch: after the area was erased by somebody else. Nobody uses one.
void codecopy_forget(void);
codearea_t *codecopy_area(void);        // NULL: nothing was looked for yet, or there was no memory for it
#else
static inline codearea_copy_t *codecopy_take(const fs_stat_t *st, uint32_t code, uint32_t at, const uint8_t *key) {
    (void)st, (void)code, (void)at, (void)key;
    return NULL;
}
static inline void codecopy_unuse(codearea_copy_t *c) { (void)c; }
static inline uint32_t codecopy_at(const codearea_copy_t *c) { (void)c; return 0; }
static inline void codecopy_made(void) { }
static inline bool codecopy_off(void) { return true; }
static inline void codecopy_poll(void) { }
static inline bool codecopy_counts(void) { return false; }
static inline void codecopy_started(const part_t *p) { (void)p; }
static inline void codecopy_ended(const part_t *p) { (void)p; }
static inline void codecopy_rest(bool rest) { (void)rest; }
static inline bool codecopy_runs(const part_t *p) { (void)p; return false; }
static inline codearea_t *codecopy_area(void) { return NULL; }
static inline uint32_t codecopy_lost(void) { return 0; }
static inline void codecopy_damaged(codearea_copy_t *c) { (void)c; }
static inline void codecopy_remember(const fs_stat_t *st, const uint8_t key[CODEAREA_HASH]) { (void)st, (void)key; }
#endif

#endif
