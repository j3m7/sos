// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Output held for a terminal that isn't there now, shown when it is again (#701: a console
// command running behind the console's lock). A bounded ring:
// - holdbuf_room() is what a writer that waits for room may still write. A job that checks
//   shell_write_space() pauses at 0, so nothing of its output is lost.
// - Output that doesn't wait (a prompt, a status line) still goes in: the oldest bytes make room,
//   and are counted.
// - holdbuf_replay() writes it all out, starting from the first whole line when the start was
//   overwritten (a cut line, or a cut escape sequence, would show as garbage), after a line
//   "[... <n> bytes not shown ...]" saying how much is missing.
//
// SSH's detached shells keep the same kind of ring in ssh/detach.c.

#ifndef SOS_HOLDBUF_H
#define SOS_HOLDBUF_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *buf;                  // cap bytes, from the caller
    size_t cap, start, len;
    size_t dropped;             // bytes overwritten since the last replay
    char dropped_last;          // the last of them: was the cut at a line's end?
} holdbuf_t;

// Empty, over `buf` of `cap` bytes.
void holdbuf_init(holdbuf_t *h, char *buf, size_t cap);

// Room left before the oldest bytes would be overwritten.
size_t holdbuf_room(const holdbuf_t *h);

// Keep `n` more bytes; past the room, the oldest go (counted).
void holdbuf_put(holdbuf_t *h, const char *s, size_t n);

// Write what is held out through `write`, with the note first if bytes were lost (its line ends
// with `eol`: "\n" or "\r\n", as the channel wants). Leaves it empty.
void holdbuf_replay(holdbuf_t *h, void (*write)(void *ctx, const char *s, int n), void *ctx,
                    const char *eol);

// Take up to `n` of the oldest bytes held into `out` (they leave the buffer); returns how many.
// The count of bytes lost stays for the caller, who shows it first (jobs: the held output of a
// background job, shown a bit at a time as the channel takes it).
size_t holdbuf_get(holdbuf_t *h, char *out, size_t n);

// Move what is held into `buf` of `cap` bytes (cap >= the bytes held), oldest first at its
// start: for a buffer that grows. The old buffer is the caller's to free.
void holdbuf_move(holdbuf_t *h, char *buf, size_t cap);

#endif
