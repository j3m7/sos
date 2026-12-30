// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's summaries: date, sender and subject of each message here, and whether only its header is, so that a list reads one
// file and not every message. The sync writes it at a folder's end, in one step. What is missing is made from the
// messages' files at the next sync; a file that can't be read is no index at all, never an error.
//
// The file is the firmware's (mail/index.h) with version 2, and bit 1 of a record's flags: only the header is here. The firmware
// takes it for no index. What a record says never changes while the message is here, so an old one is never wrong.
//
// The records stay on the card: in memory is which message has one and where, and a few blocks of them, or all
// for who asks for that (index_hold()). The file is open only
// while it is read: SOS doesn't let a sync put another in its place meanwhile, and that sync's summaries are made by the
// next one. A record that isn't where it was is looked for anew. Those that a sync makes wait
// in a block of memory, and what doesn't fit there in <index>.new, until index_save() puts all of them together.

#ifndef MAIL_APP_INDEX_H
#define MAIL_APP_INDEX_H

#include "proto/index.h"
#include "store.h"

#define INDEX_FILE_MAX (MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * STORE_MAX)
#define INDEX_BLOCK    23               // records read or kept at once: what fits in 4 KB
#define INDEX_TRIES    3                // a part of the card may be bad for good, and every row asks
#define INDEX_SPARE    (64 * 1024)      // of the memory: left free by who takes all records
#define INDEX_BLOCKS   4                // in memory: a screen of rows, or what a sync's end reads from side by side

typedef struct {
    uint32_t uid;
    uint16_t at;                        // which record of its file
    bool made;                          // of those made since it was read, not of the index
    bool header_only;
} index_entry_t;

typedef struct {
    int at;                             // which block of its file; below 0: none
    bool made;                          // of <index>.new
    unsigned used;                      // when, as index_t's `clock`
    uint8_t b[INDEX_BLOCK * MAIL_INDEX_RECORD];
} index_block_t;

typedef struct {
    unsigned n, sorted;                 // the first `sorted` are by UID, the others as they came
    bool changed;                       // since it was read or written
    bool unread;                        // the card failed while it was read: index_get() tries again, INDEX_TRIES times
    unsigned tries;                     // since index_load()
    bool failed;                        // one that was made is lost: the card didn't take it
    unsigned made;                      // records made since it was read; the last ones, made % INDEX_BLOCK, are in `fresh`
    uint32_t uidvalidity;
    char path[STORE_PATH];              // "": no file
    uint8_t *all;                       // its records, until index_let_go(); or NULL
    unsigned all_n;
    index_entry_t e[STORE_MAX];
    unsigned clock;
    index_block_t block[INDEX_BLOCKS];
    uint8_t fresh[INDEX_BLOCK * MAIL_INDEX_RECORD];
} index_t;                              // about 40 KB

void index_none(index_t *x);            // empty, and of no file
// Empty if there is none of this uidvalidity. A record that isn't right is left out.
void index_load(const char *path, uint32_t uidvalidity, index_t *x);
void index_load_all(const char *path, uint32_t uidvalidity, index_t *x);        // and holds it, as index_hold()
// In one step, and <path>.new is gone then; false: errno. Afterwards x is what index_load() would give.
bool index_save(const char *path, uint32_t uidvalidity, index_t *x);
void index_tidy(const char *path);      // removes the <path>.new of a sync that was cut: only for who syncs
// The message's record: false if there is none, or it can't be read. Only for what index_load(), index_save() or index_sort() left sorted.
bool index_get(index_t *x, uint32_t uid, mail_index_rec_t *r, bool *header_only);

// All records in memory too, up to 352 KB, for many index_get() in a row; nothing if they are there. Without that much memory, or
// when the card fails, index_get() reads its blocks as always. index_let_go() gives it back: before another index_load() or
// index_none(), and before what needs memory. x may be all zeros for it.
void index_hold(index_t *x);
void index_let_go(index_t *x);

// Only the messages that the state has here stay. At the start of the changes: then there is room for all others it can have.
void index_keep(index_t *x, const store_state_t *st);
bool index_has(const index_t *x, uint32_t uid);             // among the sorted ones
// From the message's first bytes; MAIL_HDR_WINDOW of them are looked at.
void index_put(index_t *x, uint32_t uid, bool header_only, const uint8_t *text, size_t n);
void index_sort(index_t *x);

#endif
