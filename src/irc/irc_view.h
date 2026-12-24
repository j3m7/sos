// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The screen of the `irc` command: the client's lines (irc_client.h's log), wrapped, the newest at
// the bottom; a status row; and the row the user types in. Pure C over the full-screen toolkit's
// screen (edit/screen.h), host-tested on a terminal emulator (tests/test_irc_view.c); irc_cmd.c
// makes it a view of the full-screen host.
//
// Not edit/list.h: that shows rows cut at the screen's edge, and takes letters as its keys.
//
// The rows are found again from the log for each frame, so the view keeps no text but the typed
// line. New lines start a frame only once the last one is out (irc_view_log_changed()): a
// server that never stops talking can't keep the typed line from being drawn.

#ifndef SOS_IRC_VIEW_H
#define SOS_IRC_VIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/prompt.h"
#include "edit/screen.h"
#include "irc/irc_client.h"
#include "shell/lineedit.h"

typedef enum {
    IRC_VIEW_NONE,
    IRC_VIEW_ENTER,         // a line is typed: irc_view_line()
    IRC_VIEW_NEXT,          // the next conversation
    IRC_VIEW_PREV,
    IRC_VIEW_CHANNELS,
    IRC_VIEW_LEAVE,
    IRC_VIEW_RESIZE,        // ask the terminal for its size
} irc_view_did_t;

typedef struct {
    size_t line;            // a log line's position
    size_t at;              // where in it a row starts
} irc_row_t;

typedef struct {
    screen_t scr;
    prompt_t prompt;        // the host's messages, in the status row's place
    lineedit_t edit;
    unsigned char part[4];  // a character's bytes so far
    unsigned part_len;
    size_t left;            // the first column of the typed line shown
    const irc_client_t *c;
    const char *where;      // the server's name, for the status row
    char state[24];         // "connecting" and the like; "" once logged in
    bool follow;            // the newest line is shown
    irc_row_t top, next;    // the first row shown; the next one the frame draws
    size_t seen;            // the log's end as last drawn
    bool behind;            // lines came since
    int log_waiting;
} irc_view_t;

// `c` and `where` must outlive the view. The screen has no row scratch yet (screen_set_row()).
void irc_view_init(irc_view_t *v, const irc_client_t *c, const char *where);
irc_view_did_t irc_view_key(irc_view_t *v, int key);
void irc_view_resize(irc_view_t *v, int rows, int cols);
void irc_view_state(irc_view_t *v, const char *state);
void irc_view_log_waiting(irc_view_t *v, int n);

// Something in the client changed that the status row or the log shows. The screen gets a frame
// once the one under way is out.
void irc_view_log_changed(irc_view_t *v);

// The typed line, a C string, after IRC_VIEW_ENTER; out holds LINEEDIT_MAX + 1 bytes. False if some
// of what was typed didn't fit: it isn't to be sent.
bool irc_view_line(const irc_view_t *v, char *out);
// Empty it: it was sent.
void irc_view_clear_line(irc_view_t *v);

#endif
