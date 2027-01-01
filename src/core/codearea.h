// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The part of the flash that holds copies of programs' code (#2153): what is there, where the next copy goes,
// which ones make room for it, and how one is written and erased so that a power cut at any moment leaves a
// whole copy or none.
//
// - Nothing in the flash is trusted: whoever has the board and a cable can write anything there. A header only
//   says where a copy may be. That its code is right is shown at each launch, against the program's file, and
//   not here.
// - There is no list in the flash. codearea_scan() goes from header to header and makes the one in RAM, by
//   which everything else is decided.
// - Every erase counts against a budget, on average the whole area once a day, and the places go round. One that
//   has had CODEAREA_TURN erases more than others since the boot isn't used before them, free or not. So the
//   places that can be had wear evenly, whoever makes memory short again and again. Those of copies in use
//   can't be had: the more of the area they hold, the more the rest gets of the budget.
//
// Pure C: the flash is the caller's (codearea_flash_t), and so is the clock. Host tested
// (tests/test_codearea.c). Core 0's main loop only, as with the list of shared code (core/parts.h): flash is
// written from there. Programs on either core use the copies, and none of them calls this.

#ifndef SOS_CODEAREA_H
#define SOS_CODEAREA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The area's size. Its end is fixed (24 KB below the stores), so only its beginning moves with this.
// Larger: nothing else to do, the copies stay and are found. SMALLER: what then lies before the area is neither
// found nor erased any more, by `shred` neither, so firmware that makes it smaller has to erase that part once.
#define CODEAREA_BYTES      (6u << 20)
#define CODEAREA_SECTOR     4096u
#define CODEAREA_PAGE       256u
#define CODEAREA_UNIT       8192u           // a copy begins on one: a way of the cache (CORE1_ARENA_WAY)
#define CODEAREA_UNITS      (CODEAREA_BYTES / CODEAREA_UNIT)
#define CODEAREA_SECTORS    (CODEAREA_BYTES / CODEAREA_SECTOR)
#define CODEAREA_HASH       32u
#define CODEAREA_NAME       187u            // longest name kept; a longer one is cut
#define CODEAREA_COPIES     128u            // in the list
#define CODEAREA_BORDER     32u             // code begins on one and is filled up to one, with zeros

#define CODEAREA_PACE_MS    1000u           // between two erases
#define CODEAREA_DAY_MS     86400000u       // the whole area once in this time, on average
#define CODEAREA_TURN       16u             // erases of a unit, which has two sectors
#define CODEAREA_FAILURES   3u              // sectors that don't read back right, then no more until the next boot

// `at` is from the area's start. The callers of these check nothing: codearea.c asks that it is in the area.
// Erase and program say false if it wasn't done: for a copy that is being written, that sector then counts as
// one that doesn't take. A header is gone by the zeros over its mark alone, and nobody counts that erase: who
// promises that nothing is left (`shred`) looks at the flash itself. So where
// flash may not be written for a while (new firmware on trial), codearea_rest() and no codearea_empty().
// `read` goes past the cache and the mapping: with that lost, a header that is still there would seem erased.
typedef struct {
    bool (*erase)(void *ctx, uint32_t at);                                      // a sector
    bool (*program)(void *ctx, uint32_t at, const uint8_t *from, uint32_t n);   // whole pages, from RAM
    void (*read)(void *ctx, uint32_t at, uint8_t *to, uint32_t n);
    void *ctx;
} codearea_flash_t;

typedef enum {
    CODEAREA_FREE,                          // not a copy: a free line of the list
    CODEAREA_GOOD,
    CODEAREA_DAMAGED,                       // it isn't its file's code: no launch takes it, and it goes next
    CODEAREA_LEAVING,                       // root emptied the area while it was in use: all of it goes after that
    CODEAREA_STUCK,                         // its header can't be erased: nobody takes it, and nothing goes there
} codearea_state_t;

// A copy. It stays where it is in RAM as long as it is in the list, so a launch may keep the pointer.
typedef struct {
    uint8_t state;                          // codearea_state_t
    uint16_t unit, units;                   // its place
    uint16_t users;                         // launches and programs: it isn't touched while there are any
    uint16_t wiped;                         // LEAVING: sectors erased
    uint32_t at, code;                      // the code: from the start of `unit`, and how long
    uint32_t serial;                        // of two, the later one written has the higher
    uint32_t last;                          // the higher, the later it was used; 0: not since the boot
    uint64_t file_len;
    uint8_t hash[CODEAREA_HASH];            // of the whole file, as the list of shared code has it: below
} codearea_copy_t;

// A copy goes by the key its code has in the list of shared code (core/parts.h): a program's is its file's hash, a
// library's is made from that, so neither is ever taken for the other. Here keys are only compared.

// What is to be written. All of it stays as it is until codearea_writing() says false.
typedef struct {
    uint8_t hash[CODEAREA_HASH];
    uint64_t file_len;
    uint32_t at, code;                      // at: 256 to 8447, on a border of 32
    const char *name;                       // the file's, without its directories
    void (*source)(void *ctx, uint32_t from, uint8_t *to, uint32_t n);      // the code, a piece at a time
    void *ctx;
} codearea_new_t;

typedef struct {
    const codearea_flash_t *flash;
    codearea_copy_t copy[CODEAREA_COPIES];
    uint8_t owner[CODEAREA_UNITS];          // of each unit: 1 + the copy's place in the list, 0: free
    uint32_t serial, uses;                  // the next ones
    uint32_t known;                         // units from here on weren't looked at: the list was full
    uint16_t worn[CODEAREA_UNITS];          // erases in each unit since the boot
    uint32_t behind;                        // the unit behind the last sector erased: the next place to try
    uint64_t now, credit, erased;           // ms: the clock, the budget, the last erase
    uint32_t erases, failures;              // since the boot
    uint32_t made, went;                    // since then too: copies written, and those that made room for one
    uint8_t *buf;                           // codearea_step()'s, while it runs
    bool resting;
    enum { CODEAREA_NO_JOB, CODEAREA_PLACE, CODEAREA_HEADERS, CODEAREA_ERASE, CODEAREA_PROGRAM, CODEAREA_HEADER } job;
    codearea_new_t what;
    uint32_t start, units, sector;          // of the job: its place, and the sector it is at
    bool emptying;
    uint32_t swept;                         // the sectors before this one are done
    bool left;                              // one of them still holds something: it doesn't take an erase
} codearea_t;

// What the flash holds. Nobody may be using a copy, and nothing be written. The budget is full.
void codearea_scan(codearea_t *a, const codearea_flash_t *flash, uint64_t now_ms);

// The newest copy of a file with this length, whose code is so long and lies there in the unit. hash NULL: of any.
// NULL: none.
codearea_copy_t *codearea_find(codearea_t *a, uint64_t file_len, uint32_t at, uint32_t code, const uint8_t *hash);
// Where its code is, from the area's start.
static inline uint32_t codearea_code(const codearea_copy_t *c) { return c->unit * CODEAREA_UNIT + c->at; }

// Before the first byte of it is compared, until the program is over: it stays as it is meanwhile.
void codearea_use(codearea_t *a, codearea_copy_t *c);
// After that there may be something for codearea_step() to do.
void codearea_unuse(codearea_t *a, codearea_copy_t *c);
// Its bytes aren't its file's, though the hash is. To be told while it is in use by whoever found out.
void codearea_damaged(codearea_t *a, codearea_copy_t *c);

// For `progmem`: one after the other from i = 0, NULL past the last; and its name, as it is in the flash, which
// is anybody's text: termtext_line() before it is printed. "" while it is being erased.
const codearea_copy_t *codearea_list(const codearea_t *a, unsigned i);
void codearea_name(const codearea_t *a, const codearea_copy_t *c, char name[CODEAREA_NAME + 1]);
// The how manieth it would be to make room, from 1; 0: it can't now. By what each is worth, so a hint: free room is taken first, and a new
// copy needs a stretch that is long enough, in sectors that haven't had more than their turns of erases.
unsigned codearea_goes(const codearea_t *a, const codearea_copy_t *c);
// So many sectors the budget covers at this moment, of CODEAREA_SECTORS.
uint32_t codearea_budget(const codearea_t *a, uint64_t now_ms);

// Write a copy, by codearea_step(). False: one is being written, there is one already, it doesn't fit, or nothing
// is written any more until the next boot.
bool codearea_write(codearea_t *a, const codearea_new_t *what);
// So many ms until the budget covers all of it, with what has to make room for it: 0: now. Who begins earlier may stop halfway, and the
// erases are gone for nothing.
uint64_t codearea_wait(codearea_t *a, uint64_t now_ms, const codearea_new_t *what);
static inline bool codearea_writing(const codearea_t *a) { return a->job != CODEAREA_NO_JOB; }
// Too many sectors didn't take: nothing is written until the next boot.
static inline bool codearea_off(const codearea_t *a) { return a->failures >= CODEAREA_FAILURES; }
// The one that is being written is given up. What is there of it counts as free.
void codearea_give_up(codearea_t *a);

// Root empties the area: every copy but those in use, which follow when they aren't any more. Never `shred`'s
// way: that one erases everything, and then there is no list any more.
void codearea_empty(codearea_t *a);
static inline bool codearea_emptying(const codearea_t *a) { return a->emptying; }
// In percent. And once it is over: something is still readable that no program uses.
static inline unsigned codearea_emptied(const codearea_t *a) { return a->swept * 100u / CODEAREA_SECTORS; }
static inline bool codearea_left(const codearea_t *a) { return a->left; }

// Nothing is written or erased until it is told otherwise, but for codearea_empty().
void codearea_rest(codearea_t *a, bool resting);

// At most one erase, with a page programmed before it, or one program of the flash, with a buffer in SRAM. True: there is more to do, at *due_ms.
bool codearea_step(codearea_t *a, uint64_t now_ms, uint8_t buf[CODEAREA_SECTOR], uint64_t *due_ms);

#endif
