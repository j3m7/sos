// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A progress floor for a peer that never goes quiet but hardly sends: idle timeouts restart at
// every byte, so one byte every few seconds held a connection forever (#532, audit F137/F138).
// Bytes are counted in windows; a window that ends with fewer than its minimum fails. Silence
// is left to the caller's idle timeout, which is shorter than a window. Pure C, header only, host tested (tests/test_progress.c).

#ifndef SOS_NET_PROGRESS_H
#define SOS_NET_PROGRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t window_ms;                 // when the current window started
    uint32_t bytes;                     // received in it
} progress_t;

// A new window from now: at the start, and whenever the wait isn't the peer's (our own pause).
static inline void progress_restart(progress_t *p, uint32_t now_ms) {
    p->window_ms = now_ms;
    p->bytes = 0;
}

// n bytes received now.
static inline void progress_add(progress_t *p, size_t n) {
    p->bytes = n > UINT32_MAX - p->bytes ? UINT32_MAX : p->bytes + (uint32_t)n;
}

// False if a window of window_ms has ended with fewer than min_bytes; true otherwise (then a
// new window starts if the old one ended).
static inline bool progress_ok(progress_t *p, uint32_t now_ms, uint32_t window_ms,
                               uint32_t min_bytes) {
    if ((uint32_t)(now_ms - p->window_ms) < window_ms)
        return true;
    if (p->bytes < min_bytes)
        return false;
    progress_restart(p, now_ms);
    return true;
}

#endif
