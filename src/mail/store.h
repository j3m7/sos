// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card: /var/conf/mail/<uid>/<name> (mail/account.h has the format,
// mail/mailpath.h the paths and whose an account is). Board glue over the file layer; the callers
// are the console's `mail add`, `mail remove`, `mail sent` and `mail owner` (root's: files/path.h
// protects the directory from everyone else) and any shell's reads.

#ifndef SOS_MAIL_STORE_H
#define SOS_MAIL_STORE_H

#include <stdbool.h>

#include "core/cardpaths.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/mailpath.h"

// Read the account `ref`. NULL and *a filled (with its owner), or what's wrong ("no such account",
// a parse error, no card).
const char *mail_store_load(const mail_ref_t *ref, mail_account_t *a);

// What these return when their working space can't be had: compared by address.
extern const char mail_store_oom[];

// True if a file for the account is in its owner's directory (valid or not).
bool mail_store_exists(const mail_ref_t *ref);

// The calls that change the accounts directory (add, set_sent, remove) do it as `who`, the shell
// that asked (files_cred(): FS_ROOT, as only root's commands call them); the reads (load, exists,
// the walk) go as FS_SYSTEM, SOS reading its own settings for any shell's mail. A file is
// written for its owner: it is made private (0600) and given to the account's owner, in a
// directory that is root's (/var/conf/mail/<uid>, 0700).

// Write a new account (with its sealed password) for a->owner as `who`: the directories are made
// if missing, the file is written under a temporary name and renamed into place, so a cut write
// never leaves a half account. Refuses an account that exists. NULL, or what's wrong.
const char *mail_store_add(const fs_cred_t *who, const mail_account_t *a);

// Change the account's sent= setting (append: the board APPENDs to Sent after a send; false:
// the server files its own copy). The file is rewritten through files/stage.h, so a power cut
// leaves the old file or the new one, as `who`. *changed: false if it already had that setting
// (nothing written). NULL, or what's wrong.
const char *mail_store_set_sent(const fs_cred_t *who, const mail_ref_t *ref, bool append,
                                bool *changed);

// Remove the account file (not the mail under /var/mail/<uid>/) as `who`. NULL, or what's wrong.
const char *mail_store_remove(const fs_cred_t *who, const mail_ref_t *ref);

// The mark of an account arriving (`mail owner`, permissions.md §9): <name>.from in the new
// owner's directory, holding the uid it comes from. Written before the new owner's account file,
// removed last; a run that finds it goes on. A mark is no account (its name has a '.').
const char *mail_store_mark(const fs_cred_t *who, const mail_ref_t *to, uint16_t from_uid);
bool mail_store_marked(const mail_ref_t *to, uint16_t *from_uid);
const char *mail_store_unmark(const fs_cred_t *who, const mail_ref_t *to);

// Whether the card's mail is in the shape before mail was per user (permissions.md §9, §2.2):
// a file at the top of /var/conf/mail (or a directory that is no uid's), or a /var/mail/_state
// that isn't empty. NULL if not, else the words for root: remove it and add the accounts again.
// Mail does nothing on such a card. An empty /var/mail/_state is no account's: the mount removes it.
const char *mail_store_old_shape(void);

// A walk over the accounts, a little each call (the listing is a job: `mail accounts` and the
// reader's list read one directory entry or one account per step, holding no directory open
// between steps). `only` is a uid, or MAIL_STORE_ALL for everyone's (root's listing).
#define MAIL_STORE_ALL (-1)

typedef struct {
    int only;
    bool inside;                        // reading a user's directory (uid) and not the top
    uint16_t uid;
    uint64_t outer, inner;              // where the next read is, in the top and in the user's
    bool failed;
    fs_dir_t d;                         // the open directory, for the length of one step
    fs_stat_t ent;                      // the entry read
} mail_store_walk_t;

typedef enum {
    MAIL_WALK_MORE,                     // nothing yet: call again (a step made no account)
    MAIL_WALK_ACCOUNT,                  // *ref and *a (or *err) are an account's, the next one
    MAIL_WALK_END,                      // no more; *err is NULL, or why a directory couldn't be read
} mail_walk_t;

void mail_store_walk_begin(mail_store_walk_t *w, int only);
// *ref is the account's (never NULL on MAIL_WALK_ACCOUNT, its name checked or not: *err says
// "not an account name"); *a is filled only when *err stays NULL.
mail_walk_t mail_store_walk(mail_store_walk_t *w, mail_ref_t *ref, mail_account_t *a,
                            const char **err);

// The walk run to its end, at most `max` accounts (the reader's list), calling fn for each;
// NULL, or why a directory couldn't be read (the walk's end).
typedef void (*mail_store_fn)(const mail_ref_t *ref, const mail_account_t *a, const char *err,
                              void *arg);
const char *mail_store_each(int only, unsigned max, mail_store_fn fn, void *arg);

#endif
