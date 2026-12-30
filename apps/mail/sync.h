// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One folder synced with the server (docs/design/mail-program.md §4, §5): what the files' names and the requests say goes to
// the server, what changed there comes to the card. A program may wait, so it is written from top to bottom, over
// the firmware's session (mail/session.h) and a transport that is passed in.
//
// A cut anywhere is harmless: first the server's OK or the change on the card, then the state. So may another program
// change the files at any moment: a rename or a removal of a name that has gone does nothing, and the next sync sees
// what is there.

#ifndef MAIL_APP_SYNC_H
#define MAIL_APP_SYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/session.h"

#define SYNC_SIZE_CAP   (1u << 20)      // a larger message is kept as its header
#define SYNC_SLACK      (16u << 10)     // bytes a message may have over what the server said
#define SYNC_BATCH      8               // messages asked for at once
#define SYNC_SAVE_EVERY 10              // downloads between two saves of the state

typedef struct {
    const char *folder;                 // its name as LIST gave it
    const char *maildir, *state, *requests;     // its Maildir, its state's file, the account's requests' directory
    unsigned cap;                       // how many of the newest are kept (STORE_MAX at most)
    uint32_t size_cap;                  // SYNC_SIZE_CAP at most
    uint64_t bytes_cap;                 // downloaded in this call at most; 0: no limit
    const char *trash;                  // the account's Trash as LIST has it, or NULL
    bool in_trash;                      // this folder is the one LIST marks as Trash: a delete there is for good
    const char *const *folders;         // LIST's names, which a move may have as its target
    unsigned nfolders;
} sync_opts_t;

typedef struct {
    uint32_t exists, listed;            // on the server; of them among the newest `cap`
    uint32_t downloaded, headers;       // whole messages; headers only
    uint32_t adopted;                   // files without a record, taken as they were
    uint32_t refetched;                 // files that had gone, asked for again
    uint32_t removed;                   // gone from the server, or no longer among the newest
    uint32_t renamed;                   // flags changed on the server
    uint32_t flags_sent, deleted, purged, moved;
    uint32_t left;                      // changes the server or the card didn't take: at the next sync again
    uint32_t no_target;                 // moves to a folder the server hasn't
    uint32_t unconfirmed;               // T in Trash without a yes: left alone
    uint32_t dropped;                   // changes to messages that had gone
    uint32_t old_requests, bad_requests;
    uint32_t twice;                     // messages with two files, and nothing to tell which is meant
    uint32_t oversized;                 // more came than the server had said
    uint32_t summarized;                // summaries made from files, as the index had none
    uint64_t bytes;
    bool reset;                         // the server numbered the folder anew: the copy here was emptied
    bool state_broken;                  // the state couldn't be read: taken for none
    bool uncertain;                     // the server's list wasn't whole: nothing was removed
    bool index_failed;                  // the summaries couldn't be written: at the next sync
    bool stopped;                       // by stop() or bytes_cap: the rest at the next sync
} sync_stats_t;

typedef struct {
    uint32_t (*now_ms)(void *arg);
    void (*idle)(void *arg);            // nothing came and nothing went: wait for the connection
    bool (*stop)(void *arg);            // asked between two pieces of work; NULL: never
    void *arg;
} sync_env_t;

typedef struct sync sync_t;

// About 0.2 MB; NULL: no memory. It can sync any number of folders over s, one after the other.
sync_t *sync_new(mail_session_t *s, const sync_env_t *env);
void sync_free(sync_t *y);

// False: it failed, and sync_error() says why. What was done until then is saved, as far as the card takes it.
bool sync_folder(sync_t *y, const sync_opts_t *o, sync_stats_t *stats);
const char *sync_error(const sync_t *y);

#endif
