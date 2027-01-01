// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The list of what programs share in memory: a part is the code and constants of one file, read by all that run it
// (docs/design/shared-code.md §5, §9). Only what is in the list and who uses it: no file, no memory and no chip
// is touched here. So every order of starts and ends can be tried on the PC.
//
// - A part is its content: the SHA-256 of the whole file, over bytes that core 0 has read for this very start. A path or
//   a file's time is never enough to join one.
// - How many use a part isn't kept as a number: its users are a list of references, one in each program's record. A reference
//   that is given back twice is in no list the second time.
// - A part whose last user goes is over at once, also in the middle of its loading.
//
// Core 0's main loop only, wherever the programs run: nothing here knows of core 1, and no program calls it. Each call is
// whole when it returns, so between two of them the list is always right.

#ifndef SOS_PARTS_H
#define SOS_PARTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PARTS_HASH 32u
#ifndef PARTS_MAX
// Parts at once: programs' and libraries'. One that finds no line is loaded all the same, and nobody shares it.
#ifdef SOS_CODE_IN_FLASH
#define PARTS_MAX  9u                    // one that only the writer of copies has (native/codecopy.c)
#else
#define PARTS_MAX  8u
#endif
#endif
#ifndef PARTS_USERS
// References there can be at once. At least as many, or parts_broken() takes a list that is in order for a broken one, and SOS
// stops. Where the records are (native/run_host.c) the build checks it.
#define PARTS_USERS 21u
#endif

// What only `progmem` needs. It lies with the part, in memory that no program can write.
typedef struct {
    uint32_t ino, gen;                  // the file it was read from, to see whether the path has another one now
    uint64_t size;
    int64_t mtime;
    const char *path;                   // never NULL
    bool stays_out;                     // no copy of it in flash: the file says so
} part_file_t;

typedef struct part_ref part_ref_t;
typedef struct {
    void *mem;                          // NULL: a free line of the list
    uint32_t bytes;                     // of the memory
    uint32_t at, code;                  // where the code and constants are, and how many bytes: what makes two parts the same
    uint64_t file_len;
    const part_file_t *file;
    part_ref_t *users;                  // the latest first; never empty
    uint32_t serial;                    // no other part has had it
    bool ready;                         // else it is being loaded, by its only user
    bool retired;                       // nobody else gets it: parts_retire()
    uint8_t hash[PARTS_HASH];           // once it is ready
} part_t;

// In a program's record, which has to stay where it is until parts_drop(). Zero: it has none.
struct part_ref {
    part_t *part;
    part_ref_t *next;
    uint32_t id;                        // the program's number, as in `ps`
    uint32_t waits;                     // the serial of the one part it has waited for or compared with
    bool own;                           // it has done so in vain, or for too long: it loads one itself
};

typedef enum {
    PARTS_LOAD,         // read the file into memory of its own: parts_new(), then parts_loaded()
    PARTS_COMPARE,      // read the file and only hash it, then parts_join()
    PARTS_WAIT,         // another start is loading one that may be the same: ask again at the next pass
} parts_next_t;

// What a start does next, whose file is open and so long. It waits for one other start at most, so nobody can hold it up
// by starting and killing programs. How long that one takes isn't known here: the caller sets a limit, then parts_alone().
parts_next_t parts_next(part_ref_t *r, uint64_t file_len);

// It has waited long enough: parts_next() says PARTS_LOAD from now on.
void parts_alone(part_ref_t *r);

// The file has been read and hashed: is there a part of the same content, with `code` bytes of code as this start worked out for
// itself? Then it is a user of it now. False: parts_next() says PARTS_LOAD from now on.
bool parts_join(part_ref_t *r, uint32_t id, uint64_t file_len, uint32_t code, const uint8_t hash[PARTS_HASH]);
// The caller knows that part `p` is ready and of the very file it has open, which nobody has changed since it was read
// (native/codeload.c): a user of it without a hash. For libraries, and for who copies the code itself. False: it isn't ready, or r has one already.
bool parts_join_file(part_ref_t *r, uint32_t id, part_t *p);

// A new part in `bytes` of memory the caller took for it, its `code` bytes of code at address `at`, being loaded. False: the list is full, or r has a part already, or there is
// no path (all three a bug).
bool parts_new(part_ref_t *r, uint32_t id, uint64_t file_len, void *mem, uint32_t bytes, uint32_t at, uint32_t code, const part_file_t *file);

// It is loaded. If another start has made the same one meanwhile, r is a user of that one now, and the memory of its own
// comes back, for the caller to free. NULL: it stays. Look at r->part->mem only after this.
void *parts_loaded(part_ref_t *r, const uint8_t hash[PARTS_HASH]);

// It is being loaded, and its code will be elsewhere than was said: other memory, for the same start. Who waits for it goes on waiting
// for it. What it had comes back, for the caller to free. NULL: it is ready, or none (a bug), and nothing was changed.
void *parts_move(part_ref_t *r, void *mem, uint32_t bytes, uint32_t at, const part_file_t *file);

// It is ready, and who starts from now on is to get its code elsewhere: it stays for those who have it, and for a start that is
// comparing with it already.
void parts_retire(part_t *p);

// The program is over, or its start: nothing of it runs any more, on either core. If it was the last user, the part's memory
// comes back, for the caller to free. Right at any time, with whatever r has, and again.
void *parts_drop(part_ref_t *r);

// One after the other from i = 0, in no order; NULL past the last. What it says holds until the next call that changes the list.
part_t *parts_at(unsigned i);
unsigned parts_users(const part_t *p);      // it checks the list too
// The one behind `r`, or the first with NULL; NULL: that was the last.
const part_ref_t *parts_user(const part_t *p, const part_ref_t *r);

// The caller's, and it doesn't return: a part's list has a reference that isn't its own. A program's record was moved or used
// again, and whatever is done now could free memory that a program runs in.
_Noreturn void parts_broken(void);

#endif
