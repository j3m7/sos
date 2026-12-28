// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shutdown button: the Pico Plus 2 W's BOOTSEL button, held for PWRBTN_HOLD_MS, does what
// `poweroff --halt` does (core/poweroff.h). Someone who presses it is at the board, as that
// command asks. The LED tells them how it goes:
//
//   steady on                the hold was long enough: let go; it is shutting down (at least
//                            PWRBTN_LIT_MS, so that a refusal shows too)
//   fast, even blinks        halted: safe to cut power (wdog_halt())
//   dark for PWRBTN_DARK_MS, then the usual patterns: refused; the log says why
//
// The Pico 2 W has no such pin (its button is only on the flash's chip select), so it has no
// shutdown button. pwrbtn.c needs no SDK and is host tested (tests/test_pwrbtn.c); pwrbtn_board.c
// reads the pin and halts.

#ifndef SOS_PWRBTN_H
#define SOS_PWRBTN_H

#include <stdbool.h>
#include <stdint.h>

#define PWRBTN_HOLD_MS 3000u
#define PWRBTN_LIT_MS 1000u
#define PWRBTN_DARK_MS 2000u
// Two readings further apart than this don't show one press: it may have been let go between
// them (the main loop was in a long pass), so the hold starts again.
#define PWRBTN_GAP_MS 500u

typedef struct {
    bool armed;                         // seen up since boot, or since the last hold
    bool down;
    uint32_t since_ms, last_ms;         // when this press began; the last reading
} pwrbtn_hold_t;

// One reading of the button. True once per press, when it has been down for PWRBTN_HOLD_MS. A button
// down since boot (held for USB boot mode, or stuck) counts only after it has been up. `now_ms`
// may wrap.
bool pwrbtn_hold(pwrbtn_hold_t *h, bool down, uint32_t now_ms);

typedef struct {
    pwrbtn_hold_t hold;
    enum { PWRBTN_IDLE, PWRBTN_STARTING, PWRBTN_STOPPING, PWRBTN_REFUSED, PWRBTN_DARK } state;
    uint32_t lit_ms, dark_ms;           // when the LED went on, and dark
    unsigned id;                        // poweroff_begin()'s
} pwrbtn_t;

typedef enum {
    PWRBTN_SLEEP,                       // nothing to do before the loop's next pass
    PWRBTN_AGAIN,                       // the next pass at once
    PWRBTN_HALT,                        // everything is put away: halt the board
} pwrbtn_next_t;

// One pass: a reading of the button, and the next step of a shutdown under way. `on_trial`: new
// firmware is on trial, so the board may not halt.
pwrbtn_next_t pwrbtn_step(pwrbtn_t *b, bool down, bool on_trial, uint64_t now_us);

// True while the button has the LED, with what it shows in *on.
bool pwrbtn_shows(const pwrbtn_t *b, bool *on);

// --- the board (pwrbtn_board.c), on the Pico Plus 2 W only -----------------------------------------

void pwrbtn_init(void);

// From the main loop, each pass. Doesn't return if it halts the board.
void pwrbtn_poll(void);

// pwrbtn_shows() for the board's button.
bool pwrbtn_led(bool *on);

#endif
