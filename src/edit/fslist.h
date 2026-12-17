// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FSLIST_H
#define SOS_FSLIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/fshost.h"
#include "edit/list.h"

// The list (list.h) as a view of the full-screen host (#966): a program shows rows it has (a
// folder's messages, the files of a directory), gets Enter and its own keys with the cursor's
// row, and opens what it likes on top (the pager on a message, fsedit.h's editor on a draft).
// The view holds the list's state and nothing of the rows: about 2 KB whatever their number.
//
// The client's callbacks run from the view's key or step, so they may open a view on top
// (fshost_open(), fsedit_show()), close the list (fshost_close(), with a result for the view
// under it), or change it through fslist_list(): list_changed() after rows came or went,
// list_set_status(), list_message(), list_goto(). `q` closes the list with result 0.

typedef struct fslist fslist_t;

typedef struct {
    // Enter on row i (never on an empty list). NULL: Enter does nothing.
    void (*open)(fshost_t *h, fslist_t *v, void *arg, size_t i);
    // One of the program's keys (fslist_new()'s `keys`, list_bind()'s codes) with the cursor on
    // row i, LIST_NO_ROW
    // on an empty list. `tagged`: `;` came before it, so it is meant for the tagged rows (which
    // rows are tagged is the program's to know). NULL: they do nothing.
    void (*key)(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged);
    // The program's question (list_ask(), list_choose() on fslist_list()) was answered or
    // cancelled, with the cursor on row i (LIST_NO_ROW on an empty list). `a` is valid during
    // the call. NULL: answers are dropped.
    void (*answer)(fshost_t *h, fslist_t *v, void *arg, const list_answer_t *a, size_t i);
    // Once a pass while the list is on top: the program's work without a key (a sync it
    // follows). Returns when it next has such work, as a view's step does (fshost.h):
    // FSHOST_NOW, a time, or FSHOST_NONE. NULL: FSHOST_NONE. Not called while another view
    // covers the list (the host steps only the top view, #963), and a search waits then too.
    // So work the list's step drives pauses while a view is open on top: a program that must
    // not pause it (a sync it shows) opens nothing on top until it ends (it says so, and binds
    // a key that stops it); work that must go on under a message being read belongs to the
    // view on top, or outside the views (#1364).
    uint64_t (*step)(fshost_t *h, fslist_t *v, void *arg);
    // The view opened on top of the list closed with this result (the list is drawn again
    // whole after this). NULL: ignored.
    void (*result)(fshost_t *h, fslist_t *v, void *arg, int result);
    // The view is closing (the user quit it, the client closed it, or the session went away),
    // its screen still the terminal's, before it is freed: end what the program runs for it (a
    // capture it steps) and say what there is to say with fshost_say() (shown on the view under,
    // or on the shell's error output after the last one). `cancel`: the session went away under
    // it: say nothing. NULL: nothing to end.
    void (*stop)(fshost_t *h, fslist_t *v, void *arg, bool cancel);
    // The view is gone and its memory given back: free what `arg` holds. `cancelled`: the
    // session went away under it. Called before the view under it gets its result. NULL:
    // nothing to do.
    void (*closed)(void *arg, bool cancelled);
} fslist_client_t;

// The view, not yet shown, on `src`'s rows with the cursor on the first. `title` heads the
// status row; `keys` are the program's own (list_init()). `client` and `keys` must outlive the
// view (statics). NULL if memory is short.
fslist_t *fslist_new(const fslist_client_t *client, void *arg, const char *title,
                     list_source_t src, const char *keys);
// A view that won't be shown: given back. NULL is ignored. (`closed` is not called.)
void fslist_discard(fslist_t *v);

// Show it as the host's first view, on the shell's terminal (a command: fshost_new() first).
void fslist_run(fslist_t *v, fshost_t *h, shell_t *sh);
// Show it over the current top view (from that view's key or step). False if the stack is
// full (the host has said so on the current view): the view is still the caller's.
bool fslist_show(fslist_t *v, fshost_t *h);

// The list inside, for the client.
list_t *fslist_list(fslist_t *v);

#endif
