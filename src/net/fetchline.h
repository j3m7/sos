// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// fetch's progress and status texts (#677), kept apart from fetch.c so they're host tested:
// - the size part of the status line said when the response arrives ("51892456 bytes (49.5 MB)",
//   or "size not announced");
// - the progress line drawn through shell/progline.h ("24.1 MB of 49.5 MB (48%), 205 KB/s,
//   2:01 elapsed, about 2:07 left"), its rate and time left from the last 5 to 10 s, so a
//   change of speed shows soon.
// Sizes and rates as progline.h counts them (a KB is 1024 bytes).

#ifndef SOS_NET_FETCHLINE_H
#define SOS_NET_FETCHLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FETCHLINE_RECENT_US 5000000     // the recent rate covers the last 5 to 10 s

// The recent rate: two marks of (time, bytes), moved on every FETCHLINE_RECENT_US.
typedef struct {
    uint64_t mark_us, mark_bytes;       // the newest mark
    uint64_t prev_us, prev_bytes;       // the one before: where the recent rate counts from
} fetchline_rate_t;

// At the body's start.
void fetchline_rate_start(fetchline_rate_t *r, uint64_t now_us);
// Bytes per second from the previous mark to now (from the start in the first 5 s); moves the
// marks when due. 0 before any time has passed.
uint64_t fetchline_rate_bps(fetchline_rate_t *r, uint64_t now_us, uint64_t received);

// The status line's size: "<n> bytes (<size>)" for an announced length, "size not announced"
// without one. Returns out.
const char *fetchline_size_text(char *out, size_t size, bool has_length, uint64_t length);

// The progress line: what has come and of how much, the recent rate, the time since the body
// started and, with a length and a rate, about how long is left. Returns out.
const char *fetchline_text(char *out, size_t size, uint64_t received, bool has_length,
                           uint64_t length, uint64_t elapsed_us, uint64_t bps);

#endif
