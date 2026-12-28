// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See pwrbtn.h.

#include "core/pwrbtn.h"

bool pwrbtn_hold(pwrbtn_hold_t *h, bool down, uint32_t now_ms) {
    bool gap = now_ms - h->last_ms > PWRBTN_GAP_MS;
    h->last_ms = now_ms;
    if (!down) {
        h->armed = true;
        h->down = false;
        return false;
    }
    if (!h->armed)
        return false;
    if (!h->down || gap) {
        h->down = true;
        h->since_ms = now_ms;
        return false;
    }
    if (now_ms - h->since_ms < PWRBTN_HOLD_MS)
        return false;
    h->armed = false;
    return true;
}
