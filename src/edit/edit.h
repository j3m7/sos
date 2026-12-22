// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_EDIT_H
#define SOS_EDIT_H

#include "edit/fshost.h"
#include "shell/shell.h"

#include <stdbool.h>
#include <stddef.h>

// `edit <file>`: the full-screen text editor, on the shell's channel (console or SSH). Runs as a
// raw-mode shell job (shell_run_raw) until Ctrl-Q.
void edit_command(shell_t *sh, int argc, char **argv);

// The same editor on `path` (resolved against the host's shell's directory, as `edit` does, and
// copied: the caller may reuse it at once), shown over the top view of the running host `h`: from
// that view's key or step (fsedit.h's fsedit_show()). A file that isn't there is a new one.
// Opening, the limits, the protected paths and saving are `edit`'s own, and so are the refusals,
// except that they are not printed (the shell's output is the screen): they come back in `why`
// (`cap` bytes, required, cut if it is short: 360 holds every one) as one line
// without a newline, for the caller's own bottom line ("edit: /d: too big to edit (140 KB, 128
// KB at most)": too big, no memory, a directory or a missing one on the way, a path too long, a
// read error, and the view stack full, which is refused before the file is read). The one that
// is not `edit`'s: "edit: no card" for any card that won't mount, where `edit` prints the
// mount's own message (the reason is in the log). False then, and nothing is left open or
// allocated.
//
// True: the editor is the host's top view. When it closes, the view under it gets its `result`
// callback with how it ended (fsedit.h): 0 if nothing was changed and nothing saved, FSEDIT_SAVED
// if a save went through at least once, FSEDIT_DISCARDED if changes made since the last save
// (or since opening) were dropped (the editor itself asks first: Ctrl-Q twice), both if it was
// saved and then changed again and dropped. A save that only got as far as <file>.~edit counts
// as not saved. A host that ends meanwhile (the session goes away) frees it without a result.
bool edit_file_show(fshost_t *h, const char *path, char *why, size_t cap);

// `more <file>`: the pager on a file of the card, of any size (view.c). A raw-mode shell job
// until q.
void view_command(shell_t *sh, int argc, char **argv);
// The pager on a file of the card, shown under `name` (the status row; messages start with it
// too, so a command passes its own name, or "more" to show the path): `man` uses it. On a board
// with a PSRAM pool the pager's window is the pool's, but for a file in /sys or /var/conf (or a
// `path` path_is_protected() doubts, or one not absolute): SRAM then (docs/design/psram.md §3.3).
void edit_view_file(shell_t *sh, const char *path, const char *name);
// The SRAM edit_view_file() takes on a file that isn't protected, for an admission before it:
// *state, its own and its host's, with no reserve kept, then *window, the most the window takes,
// over the reserve (0 when it will be in the PSRAM pool).
void edit_view_file_need(size_t *state, size_t *window);
// The pager on `len` bytes of text in RAM (copied), shown under `name`: for any command with
// more text to show than a screen. The copy and the window go to the PSRAM pool on a board with
// one, whatever the text: not for protected text (a /sys or /var/conf file's, a secret).
void edit_view(shell_t *sh, const char *name, const char *text, size_t len);
// The same on a HEAP_EDIT block the pager owns from here on (freed when it quits, or at once if
// it can't start): a command's captured output (`<command> | more`, shell_page()).
void edit_view_take(shell_t *sh, const char *name, char *text, size_t len);
// The pager on a command's output while the command still runs (`<command> | more`,
// shell_page_growing()): `text` is the shell's capture so far, which the pager follows and steps
// the command for (shell_pipe_feed()) until the command ends and the block becomes the pager's.
// Ctrl-C stops the command and keeps the text; q ends it and leaves. False (after saying so) if
// the pager can't start.
bool edit_view_growing(shell_t *sh, const char *name, char *text, size_t len);

#endif
