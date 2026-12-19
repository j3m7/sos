// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FSEDIT_H
#define SOS_FSEDIT_H

#include <stdbool.h>
#include <stddef.h>

#include "edit/editor.h"
#include "edit/fshost.h"
#include "shell/shell.h"

// The editor as a view of the full-screen host (#965): the editor (editor.c), the view's
// callbacks, and how much memory the text gets. What the text is, and where Ctrl-S puts it, is
// its client's: `edit` (edit.c) reads a file of the card and saves through <file>.~edit; another
// program opens it on text of its own (a draft) and gets the text back when the user saves.
//
// A client, in order:
//   1. fsedit_new(): the view, with the client's two callbacks and its own state (`arg`).
//   2. The text: fsedit_open() gives room for `len` bytes, the client fills all of it (a file
//      read straight in, no second copy), then fsedit_opened(). Or fsedit_open_text() for text
//      already in RAM (copied).
//   3. Show it: fsedit_run() as a command's first view, or fsedit_show() over the view that is
//      on top now (from that view's key or step).
// Until step 3 the view is the client's: fsedit_discard() gives it back and `closed` is not
// called. From step 3 on it is the host's, and `closed` is called once, last.

// How the editor ended: fshost_close()'s result, so the view under it gets it in its `result`,
// and the client in `closed`. Neither flag: nothing was changed and nothing saved.
#define FSEDIT_SAVED     1      // a save went through, at least once
#define FSEDIT_DISCARDED 2      // changes made since the last save (or since opening) were dropped

typedef struct fsedit fsedit_t;

typedef struct {
    // Ctrl-S: store the text. Read it with editor_export(fsedit_editor(v), ...) into `buf`
    // (`cap` bytes, the host's terminal buffer, free until this returns), a piece at a time, then
    // say how it went with fsedit_saved(), before returning. NULL: Ctrl-S says the text can't
    // be saved.
    void (*save)(fshost_t *h, fsedit_t *v, void *arg, char *buf, size_t cap);
    // The view is gone and its memory given back: `ended` is FSEDIT_* flags; `cancelled` when
    // the session went away under it (unsaved changes are lost, as FSEDIT_DISCARDED says; also
    // set when the session went just as the user quit).
    // Free what `arg` holds. Called before the view under it gets its `result`. NULL: nothing
    // to do.
    void (*closed)(void *arg, int ended, bool cancelled);
} fsedit_client_t;

// Why fsedit_open() gave no room, with the sizes for a message (fsedit_why_text()).
typedef enum {
    FSEDIT_OK,
    FSEDIT_TOO_BIG,     // `len` is over the limit (`most`)
    FSEDIT_NO_MEMORY,   // the heap can't spare `len` and the least room (`most`: what it can)
    FSEDIT_NO_BLOCK,    // no one block of `block` bytes is free, though `most` are in all
} fsedit_err_t;

typedef struct {
    fsedit_err_t err;
    size_t len, most, block;
} fsedit_why_t;

// The view, not yet shown. `client` must outlive it (a static). NULL if memory is short.
fsedit_t *fsedit_new(const fsedit_client_t *client, void *arg);

// Room for `len` bytes of text, which the caller fills whole before fsedit_opened(). `name` is
// shown in the status bar (a long one by its end). `limit`: the most text the caller takes back,
// 0 for the editor's own (EDITOR_MAX_TEXT, or `mem limit edit` in a test build).
//
// Memory: the editor's buffer is allocated whole here, for the text plus 32 KB of typing room,
// so a small text costs little while an editor sits open. Less when the heap has less to spare:
// HEAP_RESERVE is left free (a TLS handshake needs about this much, docs/tls.md), and if no block
// that size can be had (the heap is fragmented) the room is halved, down to 1 KB, before giving
// up. A text with under 1 KB left to its limit opens with what is left.
// `bulk`: the text may go to the PSRAM pool (editor_open()); then the room is what the pool's
// largest free block holds, or SRAM's above the reserve if that is more (a full pool falls back).
// NULL with `why` filled: the view can be opened again (on other text) or discarded.
char *fsedit_open(fsedit_t *v, const char *name, size_t len, size_t limit, bool bulk,
                  fsedit_why_t *why);
void fsedit_opened(fsedit_t *v);
// Both steps, for text in RAM (copied), in SRAM. False with `why` filled.
bool fsedit_open_text(fsedit_t *v, const char *name, const char *text, size_t len, size_t limit,
                      fsedit_why_t *why);
// The refusal in words, without a name before it: "too big to edit (140 KB, 128 KB at most)".
// Returns `out`.
const char *fsedit_why_text(const fsedit_why_t *why, char *out, size_t cap);

// A view that won't be shown: given back (its text too). NULL is ignored.
void fsedit_discard(fsedit_t *v);

// Show it as the host's first view, on the shell's terminal (a command: fshost_new() first, so
// the text is sized with the host's memory gone).
void fsedit_run(fsedit_t *v, fshost_t *h, shell_t *sh);
// Show it over the current top view (from that view's key or step). False if the stack is full
// (the host has said so on the current view): the view is still the caller's.
bool fsedit_show(fsedit_t *v, fshost_t *h);

// The editor inside, for the client: editor_export() and editor_saved_len() while saving,
// editor_message() for a word on opening, `modified` to mark text that isn't stored yet.
editor_t *fsedit_editor(fsedit_t *v);
// The answer to `save`: whether the text is stored, and a message for the message line.
void fsedit_saved(fsedit_t *v, bool ok, const char *msg);

#endif
