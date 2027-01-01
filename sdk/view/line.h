// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A typed line and a status row (line.c), which need no screen. libscreen.h offers them to programs; irc has them built in.

#ifndef SOS_VIEW_LINE_H
#define SOS_VIEW_LINE_H

#include <stdbool.h>
#include <stddef.h>

#include "shell/lineedit.h"

// --- a typed line ------------------------------------------------------------------------------------

// A row in which a line is typed: with the keys of the prompt, and moved sideways when it is longer than the row.
typedef struct ui_line {
    lineedit_t edit;
    unsigned char part[4];  // a character's bytes so far
    unsigned part_len;
    size_t left;            // the first column shown
} ui_line_t;

void ui_line_init(ui_line_t *l, size_t max);        // `max` bytes of text at most: 1 to LINEEDIT_MAX (0 is 1)
// False: not a key of the line. Enter, Up, Down, Page Up and Page Down never are. What a terminal would act on isn't taken.
bool ui_line_key(ui_line_t *l, int key);
// The text as a C string, `max` + 1 bytes. False if some of what was typed didn't fit: it isn't to be used.
bool ui_line_text(const ui_line_t *l, char *out);
void ui_line_clear(ui_line_t *l);
bool ui_line_empty(const ui_line_t *l);
// The line behind `prompt`, plain ASCII, in a row of `cols` columns, as a screen's render function gives it: added to `out`
// at n. Before it, in the same frame: ui_line_cursor(), which moves what is shown to have the cursor in it, and gives its
// column, from 1.
int ui_line_cursor(ui_line_t *l, const char *prompt, size_t cols);
size_t ui_line_row(const ui_line_t *l, const char *prompt, char *out, size_t n, size_t cols);

// --- a status row ------------------------------------------------------------------------------------

// A row in reverse, `cols` columns wide: `left`, and `right` at the right edge. When both don't fit, `left` is cut. For a
// screen's render function too: `out` has room for a row of that width (SCREEN_ROW_BYTES_FOR()).
size_t ui_status_row(char *out, size_t n, size_t cols, const char *left, const char *right);

#endif
