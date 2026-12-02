// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board LED's status patterns (#709): the heartbeat, or the most important thing wrong.
// Every pattern repeats every 2 s and starts with the LED on; a new pattern starts only at the
// start of a period, so one is never cut short. The heartbeat still means core 0's loop runs:
// if the loop stalls, the pattern stalls too.
//
//   no card (or not mounted)           3 short blinks
//   no Wi-Fi, or no address            2 short blinks
//   the clock not set, or not checked  1 long blink (1 s on, 1 s off)
//   a Lua script running               on, with a short dark gap
//   all fine                           1 brief blink (the heartbeat)
//
// Nothing secret: only what anyone near the board could find out anyway. Each change of the
// LED on a Pico 2 W is a bus transaction to the Wi-Fi chip, so patterns stay at 6 changes or
// fewer per period.
//
// Pure C: no Pico SDK dependency, so it runs in the host tests (tests/test_ledpat.c).

#ifndef SOS_LEDPAT_H
#define SOS_LEDPAT_H

#include <stdbool.h>
#include <stdint.h>

#define LEDPAT_PERIOD_MS 2000u
#define LEDPAT_STEPS_MAX 6

typedef enum {
    LEDPAT_HEARTBEAT,           // all fine
    LEDPAT_LUA,                 // a Lua script running
    LEDPAT_CLOCK,               // the clock not set, or not checked
    LEDPAT_NET,                 // no Wi-Fi, or no address
    LEDPAT_CARD,                // no card, or not mounted
    LEDPAT_COUNT
} ledpat_t;

// What the pattern is picked from.
typedef struct {
    bool card_ok;               // a card is mounted
    bool net_ok;                // associated, with an address (true in a build without NET)
    bool clock_ok;              // the clock is set and nothing asks for it to be checked
    bool lua_running;           // a Lua script is running on core 1
} ledpat_state_t;

// A pattern: its steps' lengths in ms, on first, then off, on, ...; they add up to the period.
typedef struct {
    const char *name;           // for docs and tests: "card", "heartbeat", ...
    uint8_t steps;
    uint16_t ms[LEDPAT_STEPS_MAX];
} ledpat_def_t;

// The pattern for a state: the first that applies, in priority order.
ledpat_t ledpat_pick(const ledpat_state_t *s);

// A pattern's definition.
const ledpat_def_t *ledpat_def(ledpat_t p);

// Plays the patterns: where it is in the current one.
typedef struct {
    ledpat_t pat;
    uint8_t step;               // the step about to start
} ledpat_player_t;

// The player at the start of a period, before its first step.
void ledpat_start(ledpat_player_t *pl);

// Starts the next step: at the start of a period, picks the pattern from s first. Sets *on to
// the LED's state for the step and returns its length in ms.
uint32_t ledpat_step(ledpat_player_t *pl, const ledpat_state_t *s, bool *on);

#endif
