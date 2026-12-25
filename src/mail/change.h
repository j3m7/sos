// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Changes made on the board to a synced folder (docs/design/email-sync.md §6a, phase 2d): a
// flag, a delete, a move, recorded in the folder's state and pushed by the next sync. Over the
// file layer (src/fs), host-buildable (tests and fuzz_mail_push call it on a RAM card); the `mail`
// commands are the shell around it and take the board's mail lock. Every card call goes as `who`,
// the cred of the shell or job that started the change (docs/design/ext4.md §4.6 rule 9).
//
// Each change runs in the order that a cut anywhere leaves harmless, and calls `hook` before
// each card step (false: stop there, as a cut would):
//   flag:          1 save the change in `pending`, 2 rename the file to its flags (maildir.h)
//   delete, move:  1 save the record as DELETE or MOVE, 2 delete the file
//   undelete:      1 save the record with no state (the next sync downloads the message again)
//   targets add:   1 the staged write of the targets file with the new name
// The state is saved first because it is the truth: from step 1 the change stands and is pushed.
// A cut after flag step 1 leaves the file under its old flags: mail_rec_file() still finds it,
// and the next complete sync's reconcile pass renames it to its record's. A cut after
// delete/move step 1 leaves a file the reconcile pass deletes. Never a STORED record without its
// file.

#ifndef SOS_MAIL_CHANGE_H
#define SOS_MAIL_CHANGE_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs.h"
#include "mail/state.h"

typedef bool (*mail_change_hook_fn)(void *arg, unsigned step);

typedef struct {
    const fs_cred_t *who;               // as whom the files are read and changed (never NULL):
                                        // the shell's (files_cred()) or the job's
    const char *maildir;                // the folder's Maildir ("/var/mail/work/.Sent")
    const char *state_file;             // its state (in a staged tree, files/stage.h)
    mail_change_hook_fn hook;           // NULL: none
    void *hook_arg;
    uint32_t uidvalidity;               // 0 (the commands: the number was resolved a moment ago),
                                        // or the folder's UIDVALIDITY when the message was
                                        // chosen (a reader, a reply's mark): a flag change,
                                        // delete, move or undelete is refused if the folder
                                        // has been reset since (another shell's sync)
} mail_change_t;

// Each returns NULL, or why not. Expected refusals (anything else is memory, or a card error
// in fs_strerror()'s words):
//   "cut"                                  the hook stopped it before a step
//   "no such message here"                 uid isn't a STORED record (gone, deleted or moved)
//   "the folder hasn't been synced"        no state file
//   "the folder's state isn't valid; sync it again"
//   MAIL_OLD_STATE, MAIL_OTHER_STATE       the state is another version of SOS's (state.h):
//                                          nothing is changed
//   "not a flag that can be changed"       flag isn't one IMAP_FLAG_* bit 0-4
//   "no such move target"                  target >= MAIL_TARGETS_MAX
//   "the folder was reset since"           c->uidvalidity set and not the folder's
//   "the folder changed since the question; nothing deleted"  (a permanent delete)
//   "that message isn't deleted or moved"  an undelete of a record with no DELETE or MOVE mark
// and for mail_targets_add(): "not a folder name that can be a target" (empty, too long, a
// control byte), "the move targets file isn't valid", "too many different move targets
// (255, never compacted): use a folder already moved to", "the move targets file is full (never
// compacted): use a folder already moved to". A flag already so is NULL (nothing
// to do); so is a rename that fails after the change was saved (the change stands).
// They touch only c->maildir's cur/, c->state_file and the targets file, and files/stage.h's
// staging directory for those (/var/tmp for /var/mail). `uid` names the message.
const char *mail_change_flag(const mail_change_t *c, uint32_t uid, unsigned flag, bool on);
// Whether why (one of the above) is final: the folder isn't synced or its state isn't valid, the
// message isn't there, the folder was reset, or not a flag. False for memory and the card, which a
// later try may get past (#915: a reply's kept \Answered mark, mail/answered.h).
bool mail_change_final(const char *why);
const char *mail_change_delete(const mail_change_t *c, uint32_t uid);
// A confirmed permanent delete (in Trash, D-2d-1): the record gets MAIL_REC_PERMANENT, and only
// such a record is ever expunged. `uidvalidity` is the folder's when the owner was asked: if it
// has changed, "the folder changed since the question; nothing deleted".
const char *mail_change_delete_permanent(const mail_change_t *c, uint32_t uid,
                                         uint32_t uidvalidity);
// Takes a delete back (also a confirmed permanent one), or a move, not yet pushed: the record's state goes
// to 0, so the next sync downloads the message again, its flags as the server last had them. The
// delete removed the file and cleared the message's pending flag changes (take_away()), and an
// undelete does not bring either back: until the sync the message is not on the card. A message
// the push has already moved to Trash has no record any more: "no such message here".
const char *mail_change_undelete(const mail_change_t *c, uint32_t uid);
const char *mail_change_move(const mail_change_t *c, uint32_t uid, unsigned target);
// Whether a move or delete of `uid` would be refused by the state as loaded: "the folder was reset
// since" (uidvalidity isn't 0 and not the folder's), "no such message here", or NULL.
const char *mail_change_refused(mail_fstate_t *st, uint32_t uid, uint32_t uidvalidity);

// A change of many messages (docs/design/mail-reader-2.md §4), of which the calls above are the case
// of one: the state is read once and saved once with every record marked (step 1: from there the
// change stands), then the files are renamed or removed one a call (step 2). A cut leaves for each
// message what it leaves for one. The caller holds the mail lock from start to end, holds the card (files_hold()), and
// checks before every step that it is the same one.
typedef enum {
    MAIL_MANY_FLAG,                     // `flag` (one IMAP_FLAG_* bit 0-4) set to `on`
    MAIL_MANY_DELETE,
    MAIL_MANY_DELETE_PERMANENT,         // confirmed: c->uidvalidity is the folder's when asked
    MAIL_MANY_UNDELETE,
    MAIL_MANY_MOVE,                     // to `target` of the targets file
} mail_many_op_t;

typedef struct {
    mail_many_op_t op;
    unsigned flag;
    bool on;
    unsigned target;
} mail_many_what_t;

typedef struct {
    uint32_t done;                      // changed, or already so (0 if the change wasn't made)
    uint32_t gone;                      // no such message here any more
    uint32_t passed;                    // it doesn't apply: deleted, moved or not on the card, or
                                        // for an undelete neither deleted nor moved
    uint32_t left;                      // files not touched yet: the next complete sync does it
    bool saved;                         // the state was written: the change is made
} mail_many_result_t;

typedef struct mail_many mail_many_t;

// Reads the state and sorts out the `n` UIDs (copied; each once); nothing is changed yet. NULL with
// the reason in *why (the refusals above).
mail_many_t *mail_many_start(const mail_change_t *c, mail_many_what_t what, const uint32_t *uids,
                             uint32_t n, const char **why);
// The next piece of work: a file at most, or a save. True while there is more.
bool mail_many_step(mail_many_t *m);
// Files done, of how many.
void mail_many_progress(const mail_many_t *m, uint32_t *at, uint32_t *n);
// The end, after the last step or before (a stop). Nothing is written here: the card may be out
// or another one. Frees m. NULL, or what failed (res->saved says whether the change stands all
// the same).
const char *mail_many_end(mail_many_t *m, mail_many_result_t *res);

// The folder flags with a local change applied (what `mail list` shows).
unsigned mail_change_seen_flags(uint16_t flags, uint16_t pending);

// The path of the record's message in `maildir`, looked at on the card, as `who`: under the name
// its record gives (mail_rec_name_flags(): one stat) or, when that isn't there, under whichever
// other flags it is: a rename that a cut or a failure left undone, or someone else's, leaves the
// name behind until a complete sync. The record's name if none is there. False if the path doesn't
// fit.
bool mail_rec_file(const fs_cred_t *who, const char *maildir, uint32_t uidvalidity,
                   const mail_rec_t *r, char *out, size_t cap);
// The same without looking at the card: the name the record gives, where the file is unless a
// rename was left undone (for a list of many, which can't pay a stat a message).
bool mail_rec_path(const char *maildir, uint32_t uidvalidity, const mail_rec_t *r, char *out,
                   size_t cap);

// `name` (as LIST gave it) in the account's targets file, appended if new (staged), as `who`. Its
// index in *index, or why not.
const char *mail_targets_add(const fs_cred_t *who, const char *targets_file, const char *name,
                             int *index, mail_change_hook_fn hook, void *hook_arg);

#endif
