// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of sos.mail: a page of a mail folder's messages on the card, and messages moved to
// another folder, for a script. No network: a move is recorded in the folder's state (mail/change.h),
// as the mail reader's `;s` does, and the next `mail sync` sends it.
//
// Whose mail: the accounts of the uid the script runs as, and no other. A script root starts runs
// as "nobody", who has none. The folder moved to has to be in the list the last sync saved.
//
// A move takes several main-loop passes, a file each, and holds the board's mail lock and the card.
// It is one change: its state is saved once with every message marked. A script stopped before that
// has changed nothing; after it the move stands, and files not removed yet are the next sync's to
// tidy (script_mail_drop()).

#ifndef SOS_SCRIPT_MAIL_H
#define SOS_SCRIPT_MAIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t uid;               // the script's (script_uid()), never the shell's
    const char *path;           // "<account>" or "<account>/<folder>": the folder as `mail folders`
                                // shows it or as the server names it; none: INBOX
    uint32_t uidvalidity;       // the folder's when its messages were listed. A list's first page
                                // may give 0 for any; a later page or a move may not
    uint32_t after;             // a list: the messages with a UID over this one (0: from the start)
    uint32_t count;             // a move: the UIDs in data
    const uint8_t *data;        // a move: script_mail_ask.h's bytes, which core 1 can write: copied
    size_t len;                 // when the move starts, not looked at again
} script_mail_req_t;

// A page of the stored messages in rising UID order, those deleted or moved here left out, into
// `out` (`cap` bytes) as script_info.h records:
//   uidvalidity, dir: the directory of the messages' files,
//   messages: a list of {uid, size, name: the file's in dir, seen, flagged, answered, header_only},
//   next: `after` for the next page; not there on the last one.
// The bytes, or 0 with *err set. All in one call, a look at the file included for a message with an
// unsent flag change: `cap` bounds that work, about 35 messages for a request's 4 KB.
size_t script_mail_list(const script_mail_req_t *q, uint8_t *out, size_t cap, const char **err);

// Move the pending move on, starting it from *q when none is. False while it isn't finished: call
// again next pass. True once it is, with the answer in out and its length in *len, or *err set.
//   moved; gone: not in the folder any more; passed: deleted, moved or not on the card already
bool script_mail_move(const script_mail_req_t *q, uint8_t *out, size_t cap, size_t *len,
                      const char **err);

// Let go of a move under way, with its lock and its hold on the card. On every way a script ends or
// is stopped: until it is let go of, script_mail_move() goes on with it, whatever *q says.
void script_mail_drop(void);

#endif
