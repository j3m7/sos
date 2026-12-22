// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Rendering a stored message for reading (docs/design/email-mime.md §7, email phase 3b): a
// stepped shell job that walks the message with mime_parse, picks the part to show (D3), decodes
// it (transfer encoding, charset, HTML, safe output) and writes the result to a text file.
//
// The render needs the board's mail lock (mail_lock_take(), mail_cmd.h) so a sync can't move the
// message under it. The caller takes it, then hands it to mime_view_render(), which releases it
// when the job ends, before `done` runs, whatever the outcome (even when it fails to start).

#ifndef SOS_MAIL_MIME_VIEW_H
#define SOS_MAIL_MIME_VIEW_H

#include <stdbool.h>
#include <stddef.h>

#include "shell/shell.h"

#define MIME_VIEW_STEP_BYTES 4096   // read per step of the job
#define MIME_VIEW_PARTS_MAX  48     // parts kept for choosing and listing (the walker reports
                                    // up to 32 leaves, plus their containers)

// flags
#define MIME_VIEW_TEXT_ONLY   1u    // the chosen text part only: no header block, no part list
#define MIME_VIEW_HEADER_ONLY 2u    // the stored file is the message's header only (over 1 MB):
                                    // the header block and a line saying so, no body
#define MIME_VIEW_OUTPUT      4u    // then the file's text to the command's output too (paced,
                                    // shell_write), in the same job, after the lock is released:
                                    // for a line with stages (`mail read a 1 | grep x`)

typedef enum {
    MIME_VIEW_DONE,                 // the file is written
    MIME_VIEW_NO_TEXT,              // TEXT_ONLY: written, but empty: the message has no text part
    MIME_VIEW_STOPPED,              // Ctrl-C or the session ended: the file is as far as it got
    MIME_VIEW_FAILED,               // said why (shell_eprintf) and called shell_job_failed()
} mime_view_status_t;

// Runs when the job ends, in its last step, with the mail lock already released and the render's
// memory given back. `out_path` is the file written (a copy the callback may use until it
// returns). It may start another job (the pager, the editor; never another render) only when the
// render is no part of a line with stages (shell_output_piped() false, or the output captured for a view by shell_capture_call(), which is no line: `mail
// reply` made for the reader) and the status isn't MIME_VIEW_STOPPED: the render's step then
// hands the shell over to it (under a capture, the capture steps the job started).
typedef void (*mime_view_done_fn)(shell_t *sh, mime_view_status_t status, const char *out_path,
                                  void *arg);

// Starts the job (shell_run_job): reads `msg_path`, writes `out_path` (replaced). The caller holds
// the mail lock and hands it over (see above). `cmd` prefixes messages ("mail read"). Returns
// false if the job couldn't start; then `done` has already run with MIME_VIEW_FAILED.
bool mime_view_render(shell_t *sh, const char *cmd, const char *msg_path, const char *out_path,
                      unsigned flags, mime_view_done_fn done, void *arg);

// The heap a render holds until its file is written (its state and the MIME walker's), for an
// admission before the lock is taken.
size_t mime_view_size(void);

// The file this shell's renders go to: /var/tmp/<uid>/mail-view-<n>.txt, in the shell's user's
// staging directory, one per live shell. out holds
// at least MIME_VIEW_PATH_MAX bytes. False, out empty, when every one belongs to another live
// shell (#530: a slot is never taken from a shell that may still have its view open).
#define MIME_VIEW_PATH_MAX 48
#define MIME_VIEW_BUSY "every mail view is in use by another session; try again when one ends"
bool mime_view_path(const shell_t *sh, char *out);

// A shell has ended (sshd's teardown): its view slot is free again, and its view file removed
// (it held a message's text).
void mime_view_forget(const shell_t *sh);

// `mail read`: the render with the header block and the part list, then the pager on the file
// (in the same step, so the card can't change between them); in a line with stages, the text to
// the output instead (MIME_VIEW_OUTPUT). Takes over the held mail lock.
void mail_view_open(shell_t *sh, const char *msg_path, bool header_only);

#endif
