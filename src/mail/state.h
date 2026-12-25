// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's sync state (docs/design/email-sync.md §5): what the card holds of one server folder,
// kept in <state dir>/<account>/<folder>.state. Pure C, host-tested and fuzzed: the file lives in
// a directory any shell may write (fs-layout.md §7), so whatever it holds is parsed strictly, and
// a file that doesn't parse is treated as no state at all (the next sync starts the folder again;
// nothing is lost but downloads).
//
// The file, little-endian:
//
//   header (32 bytes)
//     magic        8   "SOSMST2\n" ("SOSMST1\n" was the form before #1230: its records had the
//                      flags of the file's name in a byte, its message files ";2," for ":2," and
//                      other folder escapes. Such a state is an older SOS's mail, and any other
//                      "SOSMST" another version's: refused, mail_fstate_refused(), never read,
//                      changed or taken for no state)
//     uidvalidity  4   the server's UIDVALIDITY when these records were made (never 0)
//     uidnext      4   the highest UID seen + 1 (0: unknown)
//     modseq       8   HIGHESTMODSEQ with CONDSTORE, else 0
//     count        4   records that follow
//     flags        4   bit 0: this folder is the account's Trash (a delete there is permanent,
//                      D-2d-1); the other bits 0
//   records (16 bytes each, UIDs strictly increasing, none 0)
//     uid          4
//     size         4   RFC822.SIZE
//     flags        2   the server's flags as last seen (IMAP_FLAG_*)
//     pending      2   a local flag change not yet sent: bits 0-4 which flags (IMAP_FLAG_*
//                      positions), bits 8-12 their new values (a value bit only with its flag)
//     state        1   MAIL_REC_* bits
//     move_to      1   with MAIL_REC_MOVE: the target folder's index in the account's list
//     spare        2   0
//
// The file is exactly 32 + 16 × count bytes, count is at most MAIL_STATE_MAX.

#ifndef SOS_MAIL_STATE_H
#define SOS_MAIL_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_STATE_MAX        2000          // records (the cap's maximum, P1)
#define MAIL_STATE_HEADER     32
#define MAIL_STATE_RECORD     16
#define MAIL_STATE_FILE_MAX   (MAIL_STATE_HEADER + MAIL_STATE_RECORD * MAIL_STATE_MAX)

enum {
    MAIL_REC_STORED      = 1u << 0,         // the message is in the Maildir
    MAIL_REC_HEADER_ONLY = 1u << 1,         // only its header: over the size cap (P5)
    MAIL_REC_DELETE      = 1u << 2,         // deleted here; moved to Trash at the next sync (P3);
                                            // not with STORED (the file is gone, or about to be)
    MAIL_REC_MOVE        = 1u << 3,         // moved here to folder `move_to`; sent at the next
                                            // sync; not with STORED or DELETE
    MAIL_REC_PERMANENT   = 1u << 4,         // with DELETE: the owner confirmed a permanent delete
                                            // (in Trash, D-2d-1); the push expunges only these
    MAIL_REC_OVERSIZED   = 1u << 5,         // the server sent more for it than it announced
                                            // (#484). Alone: its header is fetched at the next
                                            // sync; with STORED and HEADER_ONLY: that header is
                                            // kept; with HEADER_ONLY but not STORED: its header
                                            // was too large too, and it isn't asked for again
};

typedef struct {
    uint32_t uid, size;
    uint16_t flags, pending;
    uint8_t state, move_to;
} mail_rec_t;

typedef struct {
    uint32_t uidvalidity, uidnext;
    uint64_t modseq;
    bool trash;                             // the folder is the account's Trash (header flag)
    uint32_t n;                             // records in use
    uint32_t cap;                           // room in r[]
    mail_rec_t *r;                          // sorted by uid
} mail_fstate_t;

// Read a state file (len bytes) into st, whose r[] has room for st->cap records. NULL, or what's
// wrong (st->n is then 0).
const char *mail_fstate_parse(const uint8_t *buf, size_t len, mail_fstate_t *st);

// The same in pieces, for a file read a record at a time (a state with more records than the
// account now keeps, #527): the header (MAIL_STATE_HEADER bytes) into st's header fields (st->n
// 0) and the record count; then each record (MAIL_STATE_RECORD bytes), checked against the UID
// before it (`last`, 0 for the first) and st->uidnext. NULL, or what's wrong.
const char *mail_fstate_header(const uint8_t *buf, mail_fstate_t *st, uint32_t *count);
const char *mail_fstate_record(const uint8_t *p, const mail_fstate_t *st, uint32_t last,
                               mail_rec_t *r);

// Whether the file's first `len` bytes begin a state of another form than this one's: NULL, or the
// words that refuse it. MAIL_OLD_STATE for the form before this one ("SOSMST1\n", above);
// MAIL_OTHER_STATE for any other file that begins "SOSMST" (a later SOS's, most likely: what to
// remove is not this one's to say). Every reader of a state file asks, and refuses the folder
// with these words (the sync, change.c, `mail list` and the commands that read a message,
// sos.mail) or with a line of its own that says the same (the reader's list); an account's
// commands are refused before, with mail_old_store()'s words, which name the directories
// (mail_cmd.h). None takes such a file for a broken state, which a sync starts again: bytes
// that begin no "SOSMST", or fewer than the magic's eight, are that, as they were.
const char *mail_fstate_refused(const uint8_t *buf, size_t len);
#define MAIL_OLD_STATE                                                                             \
    "the folder was stored by an older SOS and is not read: remove the account's mail and state "  \
    "directories (man mail), then mail sync"
#define MAIL_OTHER_STATE                                                                           \
    "the folder was stored by another version of SOS and is not read by this one (man mail)"

// A record with a local change not yet sent: a flag change, a delete or a move.
bool mail_rec_pending(const mail_rec_t *r);

// The flags a record's message file is named by (mail/maildir.h): the server's as last seen with
// the local change not yet sent applied, which is what `mail list` shows. IMAP_FLAG_* bits 0-4.
// The record is the truth: a file found under other flags is renamed to these (a sync's
// reconcile pass), never the record changed to the name.
unsigned mail_rec_name_flags(const mail_rec_t *r);

// The file's bytes for st into out (cap bytes, at least MAIL_STATE_HEADER + 16 × st->n). Its
// length, or 0 if it doesn't fit or st isn't valid (unsorted, a zero UID, no UIDVALIDITY).
size_t mail_fstate_write(const mail_fstate_t *st, uint8_t *out, size_t cap);

// The record for uid, or NULL.
mail_rec_t *mail_fstate_find(mail_fstate_t *st, uint32_t uid);

// Add a record in UID order. False if uid is 0, already there, or there's no room.
bool mail_fstate_add(mail_fstate_t *st, const mail_rec_t *rec);

// Remove the record for uid (nothing if there's none).
void mail_fstate_remove(mail_fstate_t *st, uint32_t uid);

// --- move targets (2d, email-sync.md §6a) ---
//
// <state dir>/<account>/folders: the server names records' move_to points at, one per line
// ('\n' after each), in order of first use. The directory is writable from any shell, so it is
// parsed strictly, and a file that breaks a rule means no move is pushed (never a guess).

#define MAIL_TARGETS_MAX      255
#define MAIL_TARGETS_FILE_MAX 8192
#define MAIL_TARGET_NAME_MAX  255           // IMAP_TOKEN_MAX

// Parse the file's n bytes (text is changed: line ends become NULs) into names[] (pointing into
// text). The number of names, or -1 if a rule is broken: over MAIL_TARGETS_FILE_MAX bytes or
// MAIL_TARGETS_MAX lines, an empty line or one over MAIL_TARGET_NAME_MAX bytes, a control byte
// (CR, NUL and the rest below 0x20, DEL) in a line, or no '\n' after the last.
int mail_targets_parse(char *text, size_t n, const char *names[MAIL_TARGETS_MAX]);

// The first sequence number of the newest `cap` of `exists` messages: max(1, exists - cap + 1)
// (§5 step 3). 0 when the folder is empty.
uint32_t mail_keep_from(uint32_t exists, uint32_t cap);

#endif
