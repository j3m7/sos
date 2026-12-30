// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See pwrbtn.h.

#include "core/pwrbtn.h"

#include "core/flashop.h"
#include "core/log.h"
#include "core/poweroff.h"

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

// The LED stays on for PWRBTN_LIT_MS all the same, then dark.
static void refused(pwrbtn_t *b, const char *why) {
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shutdown button: %s", why);
    b->state = PWRBTN_REFUSED;
}

pwrbtn_next_t pwrbtn_step(pwrbtn_t *b, bool down, bool on_trial, uint64_t now_us) {
    uint32_t now_ms = (uint32_t)(now_us / 1000);
    bool held = pwrbtn_hold(&b->hold, down, now_ms);
    char text[POWEROFF_TEXT_MAX];
    switch (b->state) {
    case PWRBTN_IDLE:
        // The main loop's longest sleep is well under PWRBTN_GAP_MS: no wake of its own needed.
        if (!held)
            break;
        b->state = PWRBTN_STARTING;     // the LED first: this pass ends with it on
        b->lit_ms = now_ms;
        return PWRBTN_AGAIN;
    case PWRBTN_STARTING:
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "poweroff --halt (from the shutdown button)");
        if (poweroff_warning())         // damaged firmware, on trial for good: said, not refused
            log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shutdown button: %s", poweroff_warning());
        else if (on_trial) {            // the trial's end would never come
            refused(b, "refused: " FLASHOP_HELD_TEXT);
            break;
        }
        b->id = poweroff_begin(true, now_us);
        if (!b->id) {
            refused(b, "refused: a 'poweroff' is waiting for open files");
            break;
        }
        b->state = PWRBTN_STOPPING;
        return PWRBTN_AGAIN;
    case PWRBTN_STOPPING:
        switch (poweroff_step(b->id, now_us, text, sizeof(text))) {
        case POWEROFF_WAITING:
            break;                      // asked again each pass: at least every 100 ms
        case POWEROFF_REFUSED:
            refused(b, text);
            break;
        case POWEROFF_READY_LOST:
            log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shutdown button: %s", text);
            return PWRBTN_HALT;
        case POWEROFF_READY:
            return PWRBTN_HALT;
        }
        break;
    case PWRBTN_REFUSED:
        if (now_ms - b->lit_ms >= PWRBTN_LIT_MS) {
            b->state = PWRBTN_DARK;
            b->dark_ms = now_ms;
        }
        break;
    case PWRBTN_DARK:
        if (now_ms - b->dark_ms >= PWRBTN_DARK_MS)
            b->state = PWRBTN_IDLE;
        break;
    }
    return PWRBTN_SLEEP;
}

bool pwrbtn_shows(const pwrbtn_t *b, bool *on) {
    *on = b->state != PWRBTN_DARK;
    return b->state != PWRBTN_IDLE;
}
