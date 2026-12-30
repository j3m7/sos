// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A progress line (#679, #677): one line on the terminal, redrawn in place at most twice a second
// while a long command runs, and cleared before its summary. Shared by tar and fetch so that
// their lines and summaries read the same.
//
// Only where someone watches a terminal: the console, or an SSH session with a pty. Not into a
// pipe or a `>` file (shell_output_piped()), not for `ssh -T` or a shell while it is detached
// (shell_has_terminal() is asked at each draw, so the line stops while detached and comes back
// after `attach`), and not when the command already prints a line per item (the caller's `want`).
// The text goes out as a message (shell_ewrite(), filtered like all terminal text); the "\r ESC[K"
// before it through shell_term_ctl(). The line is kept within the terminal's width, so it never
// wraps: a wrapped line can't be redrawn in place.

#ifndef SOS_SHELL_PROGLINE_H
#define SOS_SHELL_PROGLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

#define PROGLINE_EVERY_US 500000        // redrawn at most this often
#define PROGLINE_FMT      24            // a buffer for progline_size() or progline_time()

typedef struct {
    uint64_t drawn_us;                  // when it was last drawn
    bool on;                            // a line is wanted (progline_start())
    bool drawn;                         // a line is on the screen now
} progline_t;

// At the command's start (fetch: when the body starts). `want`: the command would draw a line
// (false with `v`, or when what it makes goes to the output). The first line comes
// PROGLINE_EVERY_US later, so a quick command never draws one. The terminal test is made again
// at each draw.
void progline_start(progline_t *p, shell_t *sh, bool want);

// Time to draw again: on, at a terminal now, and PROGLINE_EVERY_US since the last draw. Asks for
// the time only when on, so a command without a line pays nothing.
bool progline_due(progline_t *p, shell_t *sh);

// Draw the line: `head`, then `tail` (NULL: none), within the terminal's width less one column.
// What doesn't fit is cut from `tail`'s start ("...rest", for a path whose end says the most),
// then from `head`'s end. Call when progline_due() says so.
void progline_draw(progline_t *p, shell_t *sh, const char *head, const char *tail);

// Take the line off the screen, if one was drawn (else nothing at all): before any other message
// and before the summary.
void progline_clear(progline_t *p, shell_t *sh);

// For lines and summaries alike. A KB is 1024 bytes, an MB 1024 KB, as fetch has always shown.
// KB/s of `bytes` in `us`; 0 for no time.
unsigned progline_rate_kbs(uint64_t bytes, uint64_t us);
// "812 bytes", "512 KB", "98.1 MB", "305 MB", "1.2 GB": a decimal below 100 of a unit.
const char *progline_size(char buf[PROGLINE_FMT], uint64_t bytes);
// As GNU's -h has it (`ls`, `df`, `free`): "812", "4.0K", "13M", rounded up.
void progline_human(uint64_t size, char *buf, size_t len);
// "0.4 s", "42.1 s"; from a minute "41:12", from an hour "1:02:03".
const char *progline_time(char buf[PROGLINE_FMT], uint64_t us);
// Items a second, for "files/s": "0.4", "1.7", "9.9" below 10 (a whole number there would read
// "1 files/s" for anything from 1 to 2), then "12", "1830"; "0.0" for no time.
const char *progline_per_s(char buf[PROGLINE_FMT], uint64_t count, uint64_t us);

#endif
