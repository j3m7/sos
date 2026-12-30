// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's mail on the card (docs/design/mail-program.md §3 to §5). What the user wants is in the names of the files
// in cur/ and in the requests; the state is the sync's alone and says what the server had when both last agreed. Plain C
// over the C library's files, so it runs on the PC too.

#ifndef MAIL_APP_STORE_H
#define MAIL_APP_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STORE_MAX      2000             // messages of a folder
#define STORE_FILES    4096             // files in a cur/ that are read
#define STORE_PATH     256
#define STORE_NAME_MAX 255              // a folder's name as the server has it

// A file written beside `path` and put in its place. False: errno.
bool store_write(const char *path, const uint8_t *b, size_t n);

// --- the state ---
// little-endian; header (32 bytes): "SOSMST3\n", uidvalidity 4 (not 0), uidnext 4, count 4, 12 of 0; then per message, by
// rising UID, 12 bytes: uid 4, size 4, agreed flags 2, STORE_* 1, 0. The firmware refuses the file, as another version's.

#define STATE_HEADER   32
#define STATE_RECORD   12
#define STATE_FILE_MAX (STATE_HEADER + STATE_RECORD * STORE_MAX)

enum {
    STORE_HERE      = 1u << 0,          // its file was put into cur/
    STORE_HEADER    = 1u << 1,          // only its header is wanted, or here
    STORE_OVERSIZED = 1u << 2,          // the server sent more for it than it said. With STORE_HEADER but without
                                        // STORE_HERE: for its header too, so it isn't asked for again
    STORE_TRASHED   = 1u << 3,          // on a server without MOVE: its copy is in Trash, it is still to be marked here
};

typedef struct {
    uint32_t uid, size;
    uint16_t flags;                     // agreed: IMAP_FLAG_*, never DELETED
    uint8_t state;
} store_rec_t;

typedef struct {
    uint32_t uidvalidity, uidnext, n;
    store_rec_t r[STORE_MAX];
} store_state_t;

typedef enum { STATE_OK, STATE_NONE, STATE_BROKEN, STATE_OTHER, STATE_ERROR } state_load_t;

// buf: STATE_FILE_MAX bytes. STATE_OTHER: another version of SOS wrote it; STATE_ERROR: errno. *st is empty but for OK.
state_load_t store_state_load(const char *path, store_state_t *st, uint8_t *buf);
bool store_state_save(const char *path, const store_state_t *st, uint8_t *buf);     // in one step; false: errno
bool store_state_parse(const uint8_t *b, size_t n, store_state_t *st);
size_t store_state_write(const store_state_t *st, uint8_t *out);

store_rec_t *store_find(store_state_t *st, uint32_t uid);
store_rec_t *store_add(store_state_t *st, uint32_t uid);    // the one there is, or a new empty one; NULL: full, or uid 0
void store_remove(store_state_t *st, uint32_t uid);

// --- the files ---

typedef struct { uint32_t uid; uint8_t flags; } store_file_t;   // flags as in its name: IMAP_FLAG_*, DELETED for T

typedef struct {
    unsigned n;
    bool older;                         // names of an older SOS (mail/maildir.h)
    store_file_t f[STORE_FILES];        // by UID, then flags
} store_files_t;

// The messages of `uidvalidity` in <maildir>/cur. False: errno (E2BIG: more than STORE_FILES).
bool store_list(const char *maildir, uint32_t uidvalidity, store_files_t *to);
// How many messages the folder has here, by its files' names, and how many of them aren't read; for the uidvalidity of its state.
// False: there is no state, or it or the files can't be read.
bool store_count(const char *maildir, const char *state, unsigned *unread, unsigned *total);
// The first of uid's files, and how many it has.
const store_file_t *store_files_of(const store_files_t *l, uint32_t uid, unsigned *n);
// Remove the messages of every other uidvalidity. False: errno.
bool store_drop_others(const char *maildir, uint32_t uidvalidity);

// --- the requests ---
// <dir>/<uidvalidity>-<uid>-<folder's hash>.move or .purge: "SOSREQ1\n", the folder and, for a move, the target, a line each.
// Beside a move, .copied: the same text, by the sync, on a server without MOVE: the copy is at that target, and the message is
// still to be marked. To ask anew or to take it back removes that first.

typedef struct {
    uint32_t uid;
    bool purge;
    bool copied;                        // to `target`
    const char *target;                 // "" with purge; in the same block of memory as the requests
} store_req_t;

// Ask for a move to `target`, or with NULL for a delete for good (with the file's T). In one step; false: errno.
bool store_ask(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target);
bool store_unask(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, bool purge);

// Is it remembered that the copy is at this target?
bool store_is_copied(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target);
bool store_copied(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target);
// Does the request stand, for this target (NULL: for good)?
bool store_asked(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target);

// This folder's requests, by UID, malloc'd (*n of them). Those for another uidvalidity are removed and counted in *old, and
// a .copied left over is removed too; with NULL, for who only looks, nothing is. What can't be read is left alone and
// counted in *bad. False: errno.
bool store_requests(const char *dir, const char *folder, uint32_t uidvalidity, store_req_t **to, unsigned *n,
                    unsigned *old, unsigned *bad);

// mkdir -p. False: errno.
bool store_make_dirs(const char *path);

#endif
