// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The typed line and the status row of libscreen.h (line.c): what is inside, for ui.c, which makes one, and the host tests.

#ifndef SOS_VIEW_LINE_H
#define SOS_VIEW_LINE_H

#include "libscreen.h"
#include "shell/lineedit.h"

typedef struct ui_line {
    lineedit_t edit;
    unsigned char part[4];  // a character's bytes so far
    unsigned part_len;
    size_t left;            // the first column shown
} ui_line_t;

void ui_line_init(ui_line_t *l, size_t max);        // `max` bytes of text at most: 1 to LINEEDIT_MAX (0 is 1)

#endif
