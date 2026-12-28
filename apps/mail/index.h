// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's summaries: date, sender and subject of each message here, and whether only its header is, so that a list reads one
// file and not every message. The sync writes it at a folder's end, in one step. What is missing is made from the
// messages' files at the next sync; a file that can't be read is no index at all, never an error.
//
// The file is the firmware's (mail/index.h) with version 2, and bit 1 of a record's flags: only the header is here. The firmware
// takes it for no index. What a record says never changes while the message is here, so an old one is never wrong.

#ifndef MAIL_APP_INDEX_H
#define MAIL_APP_INDEX_H

#include "mail/index.h"
#include "store.h"

#define INDEX_FILE_MAX (MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * STORE_MAX)

typedef struct {
    unsigned n, sorted;                 // the first `sorted` are by UID, the others as they came
    bool changed;                       // since it was read or written
    uint8_t b[INDEX_FILE_MAX];          // the file's bytes; the header is made when it is written
} index_t;

// Empty if there is none of this uidvalidity. A record that isn't right is left out.
void index_load(const char *path, uint32_t uidvalidity, index_t *x);
bool index_save(const char *path, uint32_t uidvalidity, index_t *x);        // in one step; false: errno
// The message's record: false if there is none. Only for what index_load() or index_save() left sorted.
bool index_get(const index_t *x, uint32_t uid, mail_index_rec_t *r, bool *header_only);

// Only the messages that the state has here stay. At the start of the changes: then there is room for all others it can have.
void index_keep(index_t *x, const store_state_t *st);
bool index_has(const index_t *x, uint32_t uid);             // among the sorted ones
// From the message's first bytes; MAIL_HDR_WINDOW of them are looked at.
void index_put(index_t *x, uint32_t uid, bool header_only, const uint8_t *text, size_t n);
void index_sort(index_t *x);

#endif
