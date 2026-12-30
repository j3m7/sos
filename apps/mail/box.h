// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder as the reader shows it (docs/design/mail-program.md §3): its messages by the names of their files, newest first, with
// the requests that wait for a sync and the summaries of the index. The state is only asked for the folder's uidvalidity.
// A change is a rename or a request at once, and the sync sends it. Another program may do the same at any moment: a file that
// has gone is looked for once more under another name.

#ifndef MAIL_APP_BOX_H
#define MAIL_APP_BOX_H

#include "index.h"
#include "store.h"

typedef struct {
    const char *folder;                 // as the server has it; all of these stay the caller's, and stay
    const char *maildir, *state, *requests;
    bool trash;                         // a delete here is for good
} box_place_t;

typedef enum {
    BOX_OK,
    BOX_NOT_SYNCED,                     // no state, or a broken one: a sync makes it
    BOX_OTHER,                          // the state or the files are another version's of SOS
    BOX_ERROR,                          // errno
} box_status_t;

enum { BOX_MOVED = 1, BOX_TWICE = 2 };  // a move waits for the sync; there are two files, which only a sync settles

typedef struct {
    uint32_t uid;
    uint8_t flags;                      // IMAP_FLAG_* as in the file's name; DELETED: the sync deletes it
    uint8_t is;                         // BOX_*
} box_row_t;

typedef struct {
    box_place_t at;
    box_status_t status;
    uint32_t uidvalidity;
    unsigned n;
    box_row_t row[STORE_FILES];
    index_t index;
    bool hold;                          // the caller's: box_load() holds the index, and lets go of the one before
    // Only while it is read.
    store_state_t st;
    uint8_t buf[STATE_FILE_MAX];
    store_files_t files;
} box_t;

// About 160 KB, so not on the stack, and with `hold` up to 352 KB more in its index. Anything but OK: no rows. Again after a sync,
// or to see what others changed. b is all zeros the first time; with `hold`, index_let_go(&b->index) before it is freed.
box_status_t box_load(box_t *b, const box_place_t *at);
// The row of message uid; b->n: it has gone.
unsigned box_find(const box_t *b, uint32_t uid);
// The row of uid, or else of the next older message, or else the last one. 0 with none.
unsigned box_near(const box_t *b, uint32_t uid);
unsigned box_unread(const box_t *b);    // not those that are deleted or moved
bool box_path(const box_t *b, unsigned row, char *out, size_t cap);

// The changes. NULL: it is made, and the row says so. Or why not; the rows are read again if the message wasn't where it was,
// and if they can't be, there are none and the status is BOX_ERROR.
const char *box_flag(box_t *b, uint32_t uid, unsigned set, unsigned clear);     // SEEN, FLAGGED, ANSWERED
const char *box_delete(box_t *b, uint32_t uid);         // in Trash only after a yes: it is for good
const char *box_undelete(box_t *b, uint32_t uid);       // takes a move back too
const char *box_move(box_t *b, uint32_t uid, const char *target);       // the target as the server has it

#endif
