// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Syncing one folder to the card (docs/design/email-sync.md §5), phase 2c: read-only on the
// server (EXAMINE; local changes are pushed from phase 2d on). Over a logged-in session
// (mail/session.h) and the file layer (src/fs), so the host tests run it against a scripted
// server on a RAM-disk card; the paths come from the caller (core/cardpaths.h on the board), and
// so does the cred every file call goes as (opts.who).
//
//   1. The Maildir <maildir>/{tmp,new,cur} and the state's directory are made if missing; files
//      left in tmp/ by a cut sync are deleted. The folder's state is read (a file that doesn't
//      parse is no state).
//   2. EXAMINE (SELECT when local changes are pending) gives EXISTS, UIDVALIDITY and UIDNEXT. A
//      UIDVALIDITY other than the state's empties the local copy (its files and records), with
//      any pending change: the old UIDs mean nothing any more. Then pending changes are pushed
//      (§6a): flags with UID STORE, deletes to Trash (permanent in Trash itself), moves; UID
//      sets cut to 1000 characters; never a plain EXPUNGE. The state is saved after them.
//   3. FETCH <from>:* (UID FLAGS RFC822.SIZE) for the newest `cap` messages. A record the server
//      no longer lists among them is removed, the flags of the rest updated, and the state saved
//      before anything else (its file goes in step 5). A stored message whose flags changed has
//      its file renamed to them (mail/maildir.h), one rename a step. An EXPUNGE or a smaller
//      EXISTS while the listing is out makes it untrustworthy: then nothing is removed this time.
//   4. Each listed message not yet on the card is downloaded, newest first: UID FETCH <uid>
//      BODY.PEEK[] (BODY.PEEK[HEADER] over the size cap) into tmp/, written in 4 KB blocks,
//      then moved into cur/ and its record added. One already in cur/ under its exact name (a
//      state lost after its download) is taken as it is, not downloaded again. The state is
//      written every few messages and at the end, through files/stage.h, so a reset loses at
//      most those downloads.
//   5. Once everything is downloaded, a reconcile pass over cur/ deletes each file whose name is
//      ours but no record's (pruned, an old UIDVALIDITY's, a second copy after a lost state),
//      and renames a file under other flags than its record's to the record's name when it is
//      its message's only one (a rename that a cut or a failure left undone, a Maildir client's).
//      So a cut anywhere leaves at most a file too many or a name behind its record, never a
//      record without its file.
//   6. The summary index (#961, mail/index.h): each download's Date, From and Subject are scanned
//      as it is written, and its record appended to <folder>.idx.new before the next state save.
//      After the last save of a sync that wasn't stopped, records are made for stored messages
//      that have none (newest first, reading each one's header from its file) for up to
//      MAIL_SYNC_BACKFILL_MS (#962), and .idx.new is merged with <folder>.idx into a new .idx
//      (stage.h). The index never fails the sync: a step that can't be done leaves it as it was.
//   7. Ctrl-C (mail_sync_stop()), a full card, the per-sync byte cap, the sync's time limit
//      (MAIL_SYNC_TIME_LIMIT_MS) or a dropped connection stop it cleanly: the state written so
//      far stays valid, and the next sync goes on (the reconcile pass then waits for a sync that
//      completes).
//
// Every step is bounded: one file call or one session step at a time.

#ifndef SOS_MAIL_SYNC_H
#define SOS_MAIL_SYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "mail/session.h"
#include "mail/state.h"

#define MAIL_SYNC_PATH_MAX   320
#define MAIL_SIZE_CAP        (1u << 20)         // P5: larger messages are kept as their header
#define MAIL_SYNC_BYTES_CAP  (50u << 20)        // P7: per sync
#define MAIL_SYNC_SAVE_EVERY 10                 // downloads between state writes (the push saves
                                                // after every chunk the server took)
#define MAIL_SYNC_BATCH      8                  // messages per UID FETCH at most (§5a, #439)
#define MAIL_SYNC_SLACK      (16u << 10)        // bytes a message may exceed its announced size
// One `mail sync` downloads for at most this long from its start (all folders), so a server
// that trickles just above the session's progress floor (1 KB in 2 minutes) can't keep a
// download, and the files hold it takes (#849), open for hours. 15 minutes: a healthy first
// sync of a full folder (500 messages at ~0.35 s each, plus its bytes at Gmail's ~100 KB/s,
// email-sync.md §5a) fits with room, and even P7's 50 MB at that rate takes ~8.5 minutes.
// Past it the batch out is cut (the message under way dropped, the finished ones saved), no
// batch is sent, and no other folder starts; the next sync goes on from there. Measured on the
// steady session's clock (now_ms), not the wall clock: setting the time neither ends nor
// extends it. Past it no more changes are pushed either, and a command out in another phase
// (opening the folder, a step of a push, the listing) gets MAIL_SYNC_WAIT_GRACE_MS, from the limit
// or from when it was sent if later, so that a healthy one isn't cut half-way: then it is cut as
// a batch is.
#define MAIL_SYNC_TIME_LIMIT_MS (15u * 60 * 1000)
#define MAIL_SYNC_WAIT_GRACE_MS (60u * 1000)
// Why it stopped, for the folder's line and the log alike.
#define MAIL_SYNC_DEADLINE_WHY "the sync's time limit was reached; the next sync goes on"
// The summary index's backfill (#961, #962): how long the index pass may spend per folder and
// sync making records for stored messages that have none (adopted files, an index lost or from
// before #961), newest first. Each step opens one file or reads one 2 KB piece of its header, so
// the main loop never waits on it for long. Measured on dev-3 (#962): about 45 ms a message, 500
// in 22 s, the longest main-loop pass 37 ms meanwhile. A minute covers some 1,300 messages: the
// default cap (500) in one sync, the largest (2,000) in two. A sync's own time limit (cron) stops
// it sooner; what is left waits for the next sync.
#define MAIL_SYNC_BACKFILL_MS 60000u
#define MAIL_SYNC_WRITE_BUF  4096               // a download's data reaches the card in blocks
                                                // this size (in the sync's block: its heap check
                                                // counts it)

typedef enum { MAIL_SYNC_RUNNING, MAIL_SYNC_DONE, MAIL_SYNC_FAILED } mail_sync_result_t;

typedef struct {
    // Who asks (docs/design/ext4.md §4.6 rule 9): the shell that started the sync (mail_cmd.c:
    // files_cred() of `mail sync`'s shell, cron's runner included), for every file call of the
    // sync, its stages too. Never NULL (mail_sync_start() refuses it).
    const fs_cred_t *who;
    const char *folder;             // the server's name (as LIST gave it)
    size_t folder_len;
    const char *maildir;            // where the folder's Maildir goes ("/var/mail/work/.Sent")
    const char *state_file;         // its state ("/var/mail/_state/work/.Sent.state"), in a
                                    // staged tree (files/stage.h)
    unsigned cap;                   // messages kept (P1)
    uint32_t size_cap;              // MAIL_SIZE_CAP unless a test says otherwise
    uint32_t bytes_cap;             // what's left of the sync's MAIL_SYNC_BYTES_CAP
                                    // (mail_sync_bytes_left()); 0: all of it
    uint64_t (*clock_us)(void);     // for the timings in the stats; NULL: none kept
    // The sync's time limit (MAIL_SYNC_TIME_LIMIT_MS): when `deadline` is set, no download goes
    // on at or past deadline_ms (another command: MAIL_SYNC_WAIT_GRACE_MS more), on the clock mail_sync_step() is given (now_ms).
    bool deadline;
    uint32_t deadline_ms;
    // The card the sync began on: card_gen() (files_card_last()) must still say gen before each
    // step, else the sync fails at once and writes nothing more: another card (or the same one
    // mounted again) is not where its open files and its state belong. NULL: not checked.
    uint32_t (*card_gen)(void);
    uint32_t gen;
    // Pushing local changes (2d, email-sync.md §6a). Names as LIST gave them; the caller passes
    // only names in this sync's LIST, never typed or read from the card.
    const char *trash;              // the account's Trash folder, or NULL (deletes stay pending)
    bool in_trash;                  // this folder is the Trash LIST marks \\Trash: a confirmed
                                    // delete is permanent (D-2d-1); never for a name-only Trash
    const char *const *targets;     // move targets by the records' move_to; NULL: not in LIST
    unsigned ntargets;
    unsigned backfill;              // at most this many backfilled records a sync (0: no limit;
                                    // tests)
    uint32_t backfill_ms;           // MAIL_SYNC_BACKFILL_MS unless a test says otherwise
} mail_sync_opts_t;

typedef struct {
    uint32_t exists;                // EXISTS on the server
    uint32_t listed;                // messages among the newest `cap`
    uint32_t downloaded, header_only, removed;
    // Messages the server sent more for than it announced (#484): discarded, the rest of their
    // batch kept, and their header fetched at the next sync. The last one's UID, announced size
    // and the bytes that came.
    uint32_t oversized, oversized_uid, oversized_size;
    uint64_t oversized_seen;
    bool oversized_header;          // the last one's header was over too: given up
    uint32_t oversized_kept;        // headers kept for messages skipped as oversized before
    uint64_t bytes;                 // message bytes received this sync, kept or not (P7)
    bool reset;                     // UIDVALIDITY changed: the local copy was emptied
    bool unreliable;                // the folder changed while being listed: nothing removed
    bool short_listing;             // ...because it listed fewer messages than it has (#528)
    uint32_t trimmed;               // records over the account's cap dropped at load (#527)
    bool state_broken;              // the state file wasn't valid: the folder started again
    uint32_t cleaned;               // files in cur/ no record named, deleted (reconcile pass)
    uint32_t pushed_flags;          // flag changes the server took (one per message and flag)
    uint32_t pushed_deletes;        // moved to Trash
    uint32_t permanent;             // deleted for good (in Trash, UIDPLUS)
    uint32_t pushed_moves;
    uint32_t left_pending;          // changes the server refused or couldn't take this time
    uint32_t flagged_only;          // deletes in Trash flagged \\Deleted, not expunged (no
                                    // UIDPLUS: a plain EXPUNGE is never sent)
    uint32_t unconfirmed;           // deletes in Trash not confirmed permanent: dropped, the
                                    // messages back in the list (delete again to be asked)
    uint32_t self_dropped;          // deletes or moves whose destination is this folder itself
                                    // (a Trash LIST doesn't mark, a move to itself): dropped, the
                                    // messages back in the list
    uint32_t dropped_pending;       // changes dropped: a UIDVALIDITY reset, the message gone, or
                                    // more local changes than the account's cap keeps (#527)
    uint32_t refetched;             // records whose file had gone from cur/: downloaded again
                                    // (#531)
    uint32_t adopted;               // files already in cur/ taken as their message's, under its
                                    // exact name, before downloading
    uint32_t renamed;               // files renamed to their record's flags: changed on the
                                    // server (the listing), or found under others (reconcile)
    bool stopped;                   // by mail_sync_stop() or a cap: the rest waits for next time
    bool late;                      // ...by the sync's time limit (MAIL_SYNC_DEADLINE_WHY)
    bool cut;                       // ...and the session was ended to stop a batch's download
                                    // (§5a): no other folder can be synced on it this time
    // Timings (with opts.clock_us): downloads from UID FETCH sent to the file in cur/, the card
    // writes inside them, and the state saves.
    uint64_t dl_us, write_us, save_us;
    uint32_t saves;
    // The summary index (#961, mail/index.h): records made as messages were downloaded, made by
    // the backfill from files already stored, and in the folder's .idx after the index pass
    // (written again or found complete; 0 when the pass didn't run); the pass's time.
    uint32_t index_made, index_backfilled, index_records;
    uint64_t index_us;
    bool index_cut;                 // the card changed during the index pass: left as it was
    const char *stop_why;           // why it stopped early (NULL if it finished)
} mail_sync_stats_t;

typedef struct mail_sync mail_sync_t;

// What's left of the per-sync cap (P7: one `mail sync`, however many folders) after `used`
// bytes: the bytes_cap for the next folder, or 0 when nothing is (don't start it).
uint32_t mail_sync_bytes_left(uint64_t used);

// Whether now_ms is at or past deadline_ms (milliseconds that wrap after 49 days: the two are
// compared as a difference, within 24 days of each other).
bool mail_sync_past(uint32_t now_ms, uint32_t deadline_ms);

// Size of a mail_sync_t for `cap` messages (the caller allocates it, so the heap tag is its).
size_t mail_sync_size(unsigned cap);

// Start syncing over s (MAIL_S_READY). The options' strings must stay valid until the end. False
// (with mail_sync_error()) if the options are invalid.
bool mail_sync_start(mail_sync_t *y, mail_session_t *s, const mail_sync_opts_t *o);

// Advance. RUNNING until DONE or FAILED; the session is READY again after DONE.
mail_sync_result_t mail_sync_step(mail_sync_t *y, uint32_t now_ms);

// Stop at the next safe point (after the message being downloaded, its tmp file deleted): the
// state is written and the result is DONE with stats.stopped.
void mail_sync_stop(mail_sync_t *y);

const mail_sync_stats_t *mail_sync_stats(const mail_sync_t *y);
const char *mail_sync_error(const mail_sync_t *y);

// Ctrl-C, when the job is dropped at once: the message being downloaded is dropped (its tmp
// file deleted) and the state as it stands is written now. False if there was nothing valid to
// write yet (before the folder was opened) or the write failed. Then call mail_sync_end().
bool mail_sync_save_now(mail_sync_t *y);

// Close any open file (after FAILED, or to drop a sync under way). Safe to call more than once.
void mail_sync_end(mail_sync_t *y);

#endif
