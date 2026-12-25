// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card a job works on, and the holds on open files (files.c). Apart from files.h so that code
// without a shell (files/stage.c, script/script_held.c, host tested on the card in memory) can take a
// hold.

#ifndef SOS_FILES_HOLDS_H
#define SOS_FILES_HOLDS_H

#include <stdbool.h>
#include <stdint.h>

// The card a job works on (#446). After a card is pulled and one is put back (another, or the
// same again), a path names a file on the card mounted then: work that carries a path from one
// main-loop pass to the next (a .part deleted at the end, a file opened late, a directory opened
// again, a save) must not act on it. A job takes files_card() once it has mounted the card, and
// asks files_card_changed() before every step that uses a path again; on true it stops and says
// FILES_CARD_CHANGED. (The layer itself refuses the old card's open handles: FS_STALE.) Steps
// within one pass need no check: the card can't change under a running call.
typedef uint32_t files_card_t;
files_card_t files_card(void);                  // the mounted card now (fs_card_id(); 0: none)
bool files_card_changed(files_card_t card);     // unmounted, or mounted again, since `card`
// The card mounted last, also while none is mounted now (until the next mount): for work that
// stops at another mount but lets an unmount pass, as the mount count did before the layer's card
// id said 0 while unmounted (decision Q5): the log writer waits for a new mount, and a mail sync
// stops on another card but fails its writes on none. 0 before the first mount.
files_card_t files_card_last(void);
#define FILES_CARD_CHANGED "the card changed"

// Whatever keeps a file or directory open from one main-loop pass to the next holds the files
// layer meanwhile: file commands, SFTP handles, the pager, a staged write (files/stage.c), a
// script's held file (script/script_held.c), a program's open files (files/openfiles.c). `sd format` and
// `sd unmount` refuse while any hold counts (files_busy()), since they would cut the open file.
// files_hold() returns the hold, to give back with files_release() exactly once. A hold counts
// only for the card it was taken on: once another mount happened (a card pulled and mounted
// again), or while no card is mounted, the count starts again from 0, and releasing a hold of an
// older card changes nothing. So a holder forgotten on the old card (an idle SFTP handle, the
// pager) doesn't keep the commands refusing, the count never goes below 0, and an old hold never
// takes one of the new card's away. The hold is the card it was taken on (files_card()), so a
// job that holds the files layer from its start can ask files_card_changed(hold).
typedef files_card_t files_hold_t;
bool files_busy(void);
int files_holders(void);        // the holds that count now (shown when the commands refuse)
files_hold_t files_hold(void);  // one more holder of open files
void files_release(files_hold_t hold);

#endif
