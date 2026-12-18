// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FSPAGER_H
#define SOS_FSPAGER_H

#include <stdbool.h>

#include "edit/fshost.h"

// The pager (pager.c) as a view on top of the current view of a full-screen host (#963), as
// fsedit_show() is to fsedit_run(): a program that is already running a host (a list of
// messages) opens it on a file of the card, reads it, and gets back to where it was. `more`,
// `man` and the pipe pager start a host of their own with the pager as its first view
// (edit.h); they are the same view with no client.
//
// The client is the program that opened it. It sees the keys first and hears of the end.

typedef struct {
    // A key (keys.h, as the view has it: Shift+Left arrives as Left) for the pager, tried before
    // the pager's own: true if the client took it, so the pager never sees it. The keys the
    // pager would have used (d, u, g, F...) are the client's to take, and Left too ("back",
    // where the pager scrolls columns); the pager's Ctrl-D, Ctrl-U, Home and `<` still scroll
    // as those did. Not asked while the pager has the keyboard for itself (a search being typed,
    // a scan in progress): the client sees no key then, Ctrl-C included. It may close the view
    // with fshost_close(h, result), so the view under it gets `result` (the pager doesn't see
    // that key, whatever the client returns). NULL: every key is the pager's.
    bool (*key)(fshost_t *h, void *arg, int key);
    // The view is gone and its memory given back: free what `arg` holds. `cancelled`: the
    // session went away under it. Called before the view under it gets its `result`, and while
    // the host still counts the view on its stack: it must not call fshost_message(),
    // fshost_open() or fshost_close() (only the view under it, in its `result`, may say or open
    // things). `arg` must stay valid until that `result` has run, so state the list reads there
    // is not what `closed` frees. NULL: nothing to do. (Not called if the view never opened:
    // edit_view_file_show() was false.)
    void (*closed)(void *arg, bool cancelled);
} fspager_client_t;

#if SOS_HAVE_FILES
// Open the pager on the file `path` (absolute) over the host's current top view, from that
// view's key or step, read as `sh`, the shell the host runs on. `name` heads the status row and
// the messages. `client` must outlive the view (a static) and may be NULL; `arg` is the
// client's. The card must be mounted. The pager closes with result 0 when the user quits it
// (q, Q, Ctrl-Q, Ctrl-X, Ctrl-C: a client that wants one of these for itself takes it).
// False if it didn't open: the reason is on the current view's bottom line (a file that isn't
// there, a directory, no card, no memory, a full stack), and `arg` is still the caller's.
// The window is in the PSRAM pool on a board with one, but for a protected `path` (as
// edit_view_file(): /sys, /var/conf, a doubt, or not absolute): SRAM then.
bool edit_view_file_show(fshost_t *h, shell_t *sh, const char *path, const char *name,
                         const fspager_client_t *client, void *arg);
#endif

#endif
