// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder as the mail reader's list shows it (docs/design/mail-reader.md §3): the folder's
// records, a row for each message it lists (newest first), and the summaries of the rows on
// screen, from the folder's index (index.h). Over the file layer (src/fs) as the cred the caller
// gives, host-built (tests/test_mailbox.c); it takes no lock and holds no file or card state
// between calls: the state is read whole by mailbox_open() and mailbox_reload() and the index
// is opened and closed inside mailbox_window(), so an idle reader never blocks `sd unmount`.
// The caller checks that the card is mounted and is the same one (files_card_changed()) before
// each call. A change is made by mail_change_*() (change.h), which writes the state itself; the
// reader then calls mailbox_reload() rather than patching its copy, so change.c's rules are
// the only ones.
//
// Rows. A message is a row when its record is STORED, DELETE-marked, moved (MOVE: until a sync has
// sent the move) or due (no state bit at all). A DELETE-marked or moved row is dim: the change took
// the file away at once and cleared the message's pending flag changes, so mailbox_on_card() is
// false and a flag, delete or move on it is refused ("no such message here", change.h): the reader
// says "deleted: u undeletes" or "moved: u takes it back" first (mailbox_deleted(),
// mailbox_moved()). A due row is one whose file is not on the card but the server still lists the
// message: after mail_change_undelete(), or after a sync that stopped before downloading it; every
// sync downloads it again (unless the message has fallen out of the newest `cap`, when the sync
// drops the record), and until then the reader says "(not on the card: $ fetches it)" and doesn't
// open it. `mail list` shows neither. Its numbers count the STORED ones only, so a row's number is
// not a message's: a message is always named by its UID, and the UIDVALIDITY it was chosen under
// (mailbox_uidvalidity()) goes in mail_change_t.uidvalidity, so a folder another shell's sync has
// reset since refuses the change rather than hit another message.
//
// Summaries come from two files (index.h): the .idx, and the .idx.new that a sync which stopped
// (Ctrl-C, the download cap, the deadline) leaves unmerged, whose records are the newest
// messages'. A row's summary is looked up in the .idx first, then the .idx.new. The directory is
// writable by any shell, so each file is checked before any record is used (the header, the
// UIDVALIDITY, the size, strictly increasing UIDs in the .idx, a record that parses and has the
// UID asked for); one that fails gives rows with no summary, never wrong ones.
//
// Memory (§6), all under HEAP_MAIL: the block with the paths, one 4 KB read piece and a file
// handle is FS_HEAP_FILES (it embeds a handle and is fs_read()'s target); the records (2000 x
// 16 B, whatever the folder holds, so a reload never allocates), the row map (2000 x 2 B), the
// summary cache (181 B a row kept: 64 rows, 12 KB, at the least, and 264, 48 KB, at the most;
// mailbox_open()'s caller says) and the .idx.new's UID map (2000 x 8 B, filled only when a
// stopped sync left one) are HEAP_BULK: 64 KB to 100 KB.
// The tags (2000 x 4 B, HEAP_BULK too) are there only while something is tagged, and the limit's
// matches (as many) only while there is a limit.

#ifndef SOS_MAIL_MAILBOX_H
#define SOS_MAIL_MAILBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"

typedef struct mailbox mailbox_t;

typedef enum {
    MAILBOX_OK,
    MAILBOX_NOT_SYNCED,         // no state file: the list is empty; a sync makes it
    MAILBOX_INVALID,            // the state doesn't parse: empty; the next sync starts again
    MAILBOX_OTHER,              // the state is another version of SOS's (state.h,
                                // mail_fstate_refused()): empty, and no sync reads it
    MAILBOX_UNREADABLE,         // the card couldn't be read: empty (a later reload may work)
    MAILBOX_NO_MEMORY,          // mailbox_open() only: nothing allocated, *mb is NULL
    MAILBOX_BAD_PATH,           // mailbox_open() only: a path too long; *mb is NULL
} mailbox_result_t;

// The rows a mailbox keeps summaries for, which mailbox_open()'s caller chooses (`keep`): no
// window may ask for more, since a row outside the last window has no summary to show.
// MAILBOX_KEEP_MIN is a search step's rows (list.h's LIST_SCAN_ROWS), and so the list of a
// 65-row screen: what a caller whose HEAP_BULK is SRAM takes, with its screen held to those rows
// (the reader on a board without PSRAM). MAILBOX_KEEP_MAX is the list of the tallest screen
// (screen.h's SCREEN_ROWS_MAX, less its status row) with the rows around it, 263, and one for a
// round number: for a caller whose bulk memory is PSRAM.
#define MAILBOX_KEEP_MIN 64
#define MAILBOX_KEEP_MAX 264
// The rows kept beyond the ones asked for, half before and half after, so that scrolling a few
// rows doesn't read again; fewer where `keep` has no room for them (a 24-row screen's list in a
// mailbox that keeps 64 has 41). None for a window of exactly LIST_SCAN_ROWS rows, which is a
// search's step (and the frame of a 65-row screen).
#define MAILBOX_WINDOW_SLACK 64

// The bytes mailbox_open(keep) takes from SRAM now, the free memory the caller must leave
// (heap_reserve()) included: for `heap_admits(need)` and the refusal "not enough free memory to
// open INBOX (<need> KB needed, <free> KB free)". Less on a board whose PSRAM pool has room for
// the bulk blocks.
size_t mailbox_open_need(size_t keep);

// Open the folder whose Maildir is `maildir` and whose state file is `state_file` (both copied;
// files are read as `who`, which must outlive the mailbox), and read its state. Unless
// MAILBOX_NO_MEMORY or MAILBOX_BAD_PATH, *mb is a mailbox: with MAILBOX_NOT_SYNCED,
// MAILBOX_INVALID, MAILBOX_OTHER or MAILBOX_UNREADABLE its list is empty (the reader says why, and a sync and
// mailbox_reload() fill it). `keep`: the rows it keeps summaries for, taken as MAILBOX_KEEP_MIN
// at least and MAILBOX_KEEP_MAX at most; the caller asks mailbox_window() for no more.
mailbox_result_t mailbox_open(mailbox_t **mb, const fs_cred_t *who, const char *maildir,
                              const char *state_file, size_t keep);
// Read the state again, into the same blocks (nothing allocated). The rows and records are those
// of the file now; the summaries cached are kept (a summary never changes once indexed) unless
// the folder's UIDVALIDITY changed. After a sync (this shell's or another's) the caller also
// drops them (below): it may have made index records for messages that had none.
mailbox_result_t mailbox_reload(mailbox_t *mb);
// The same mailbox for another folder's files, read: for a folder that was never synced when it
// was opened (a guessed path) and has a state now, where the sync made it. MAILBOX_BAD_PATH, with
// nothing changed, if a path is too long. Nothing is allocated.
mailbox_result_t mailbox_retarget(mailbox_t *mb, const char *maildir, const char *state_file);
void mailbox_close(mailbox_t *mb);          // NULL is fine

// The outcome of the last open or reload.
mailbox_result_t mailbox_status(const mailbox_t *mb);
// The folder's UIDVALIDITY (0 with no state), and its Maildir and state file as given.
uint32_t mailbox_uidvalidity(const mailbox_t *mb);
const char *mailbox_maildir(const mailbox_t *mb);
const char *mailbox_state_file(const mailbox_t *mb);
// The folder is the account's Trash (a delete there is permanent, state.h).
bool mailbox_is_trash(const mailbox_t *mb);

// --- rows: row 0 is the newest message --------------------------------------------------------

size_t mailbox_rows(const mailbox_t *mb);
uint32_t mailbox_uid(const mailbox_t *mb, size_t row);      // 0 for a row that isn't there
// The row of message `uid`; false if it isn't a row.
bool mailbox_find(const mailbox_t *mb, uint32_t uid, size_t *row);
// The IMAP_FLAG_* flags with a local change not yet pushed applied (change.h
// mail_change_seen_flags()); 0 for a row that isn't there.
unsigned mailbox_flags(const mailbox_t *mb, size_t row);
bool mailbox_deleted(const mailbox_t *mb, size_t row);      // marked deleted: its file is gone
bool mailbox_moved(const mailbox_t *mb, size_t row);        // moved, not sent yet: likewise
bool mailbox_header_only(const mailbox_t *mb, size_t row);  // only its header is on the card
bool mailbox_on_card(const mailbox_t *mb, size_t row);      // its file is (STORED)
// The row of message `uid`, else of the next older one that is a row, else the last; 0 with none.
size_t mailbox_near(const mailbox_t *mb, uint32_t uid);
// The first row from the top that is not seen, deleted or moved; 0 when there is none.
size_t mailbox_first_unread(const mailbox_t *mb);
// The messages on the card (their files are) that are not seen, as of the last read.
size_t mailbox_unread(const mailbox_t *mb);
// The folder's messages, those a limit hides too: how many mailbox_rows() would be without one, how
// many of them are newer than `uid`, and the newest one's UID (0 with none).
size_t mailbox_all(const mailbox_t *mb);
size_t mailbox_newer(const mailbox_t *mb, uint32_t uid);
uint32_t mailbox_newest(const mailbox_t *mb);
// Whether message `uid`'s file is on the card, a row or hidden by a limit, and then its flags.
bool mailbox_here(const mailbox_t *mb, uint32_t uid, unsigned *flags);

// --- tags: the messages a `;` key acts on (docs/design/mail-reader-2.md §4) ----------------------
// Kept by UID, here only: a reload keeps them (one whose message went stays, to be counted as gone
// by what acts on it, until mailbox_tags_trim()), a reset of the folder or another one drops them.
bool mailbox_tagged(const mailbox_t *mb, uint32_t uid);
// Tagged, or not any more. The first tag takes 8 KB of HEAP_BULK, given back with the last: false if
// there isn't room (or 2000 are tagged).
bool mailbox_tag(mailbox_t *mb, uint32_t uid, bool on);
size_t mailbox_tags(const mailbox_t *mb, const uint32_t **uids);    // how many; the UIDs, rising
void mailbox_tags_trim(mailbox_t *mb);      // forget those not in the folder any more
void mailbox_tags_clear(mailbox_t *mb);     // forget them all

// --- the limit: only the messages that match are rows (docs/design/mail-reader-2.md §6) ----------
// mailbox_limit_start(), then mailbox_limit_step() until it isn't MORE. The rows stay as they were
// until it is DONE; then they are the messages that matched, by UID, whatever becomes of their
// flags, over every reload: mail that came since is not a row until the caller looks again (with
// mailbox_limit()'s own text). A reset of the folder or another one drops the limit, and so does a
// reload while it is looked for. The summaries cached are lost to a step: not while a frame is part
// out.
#define MAILBOX_LIMIT_NO_ROOM "not enough free memory for a limit"
typedef enum {
    MAILBOX_LIMIT_MORE,
    MAILBOX_LIMIT_DONE,
    MAILBOX_LIMIT_FAILED,       // the index couldn't be read, or the folder was: no limit any more,
} mailbox_limit_t;              // every message is a row
// Look for the messages `text` (limit.h) holds for. NULL, or why not, with nothing changed. The
// first limit takes 8 KB of HEAP_BULK, given back with it.
const char *mailbox_limit_start(mailbox_t *mb, const char *text);
// One pass: up to LIST_SCAN_ROWS messages' summaries; all of them at once if it needs none. `keep`:
// a message that is to be a row though it doesn't match (the cursor's as this pass is made, so that
// a look nobody asked for doesn't put another one under it); 0 for none.
mailbox_limit_t mailbox_limit_step(mailbox_t *mb, uint32_t keep);
// The messages looked at, and those that nothing but their missing summary kept out (but for the
// deleted and moved ones, which no sync could give one).
void mailbox_limit_progress(const mailbox_t *mb, size_t *at, size_t *no_summary);
const char *mailbox_limit(const mailbox_t *mb);     // its text; "" with none
void mailbox_limit_clear(mailbox_t *mb);            // every message is a row again

// LIST_BOLD when the row is not seen, LIST_DIM when it is deleted or moved (edit/list.h).
unsigned mailbox_attr(const mailbox_t *mb, size_t row);
// The path of message `uid`'s file ("<maildir>/cur/<name>") from its record, whatever the
// record's state (mailbox_on_card() says whether the file is there). A flag change renames the
// file, so a path is good only as of the last open or reload: it is made from the records as
// they are now, never kept; ask again after a reload. False if the folder has no record for it
// or the path doesn't fit.
bool mailbox_msg_path(const mailbox_t *mb, uint32_t uid, char *out, size_t cap);

// --- summaries and text ----------------------------------------------------------------------

// The rows asked for next are [first, first + n), n at most the mailbox's `keep` (more are cut
// to it: the rows past them stay unread): reads the index for them unless the cache has them
// all, keeping up to MAILBOX_WINDOW_SLACK more rows around them (see there), so scrolling a few
// rows doesn't read again. One binary search by UID in the .idx, then sequential
// reads in 4 KB pieces up to the window's newest UID; for the rows it has none for, the
// .idx.new (read whole the first time, into a map by UID). Each file is closed again. A file
// that is missing, or isn't this folder's (header, UIDVALIDITY, size), or an .idx whose UIDs
// don't strictly increase, gives no summaries; a record that doesn't parse is just that row's.
// False only if the card couldn't be read (the cache is then empty).
bool mailbox_window(mailbox_t *mb, size_t first, size_t n);
// Whether the cache has been asked for row `row` (mailbox_window() covered it): its summary, or
// the fact that there is none, is known without reading the card. For a caller that must not
// touch the card (it is unmounted) and still draws the rows it has.
bool mailbox_row_cached(const mailbox_t *mb, size_t row);
// Forget every cached summary (after a sync: a message may have its record now, and one that
// had none is cached as having none).
void mailbox_drop_summaries(mailbox_t *mb);

// How a row of `cols` columns is divided: the flags (MAILBOX_FLAGS_W columns, as `NFAD`: N not
// seen, F flagged, A answered, D deleted, M moved), a space (`*` on a tagged row), then
//   date     MAILBOX_DATE_W columns "Mon dd hh:mm" in the saved zone, and a space, from
//            MAILBOX_DATE_FROM columns up, else none
//   sender   `sender` columns, a space
//   subject  `subject` columns, the rest
// The sender is 20 columns, and below MAILBOX_DATE_FROM, where the date goes, what leaves the
// subject at least 23 columns, down to 6 columns at 35 columns; under 35 the sender stays 6 and
// the subject takes the rest, which is 8 columns at 20 and 0 under 13. Always date + sender +
// subject + the separators within `cols`. Tested for 20 to 200 columns (test_mailbox.c).
#define MAILBOX_FLAGS_W    4
#define MAILBOX_DATE_W     12
#define MAILBOX_DATE_FROM  64
#define MAILBOX_SENDER_MAX 20
#define MAILBOX_SENDER_MIN 6
#define MAILBOX_SUBJECT_MIN 23

typedef struct {
    unsigned date;              // 0 or MAILBOX_DATE_W
    unsigned sender, subject;
} mailbox_layout_t;

mailbox_layout_t mailbox_row_layout(unsigned cols);

// Row `row` as the list's text (list_source_t.row): flags, date, sender, subject in the
// columns of mailbox_row_layout(cols), each by list_cell(), the whole at most `cap` bytes. The
// summary comes from the cache (mailbox_window() first); a row the index has none for shows "-"
// for the date and "(no summary: $ builds it)" for the subject, and a row the cache was never
// asked for (no window covered it, or its read failed) "(summary not read)": a sync is not what
// that one is missing.
void mailbox_row_text(const mailbox_t *mb, size_t row, char *out, size_t cap, size_t cols);

#endif
