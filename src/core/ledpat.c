// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board LED's status patterns (ledpat.h, #709).

#include "core/ledpat.h"

#include <stddef.h>

// Short blinks: 120 ms on, 250 ms apart, so 2 and 3 can be counted at a glance.
static const ledpat_def_t defs[LEDPAT_COUNT] = {
    [LEDPAT_HEARTBEAT] = {"heartbeat", 2, {50, 1950}},
    [LEDPAT_LUA] = {"lua", 2, {1850, 150}},
    [LEDPAT_CLOCK] = {"clock", 2, {1000, 1000}},
    [LEDPAT_NET] = {"net", 4, {120, 250, 120, 1510}},
    [LEDPAT_CARD] = {"card", 6, {120, 250, 120, 250, 120, 1140}},
};

// Highest priority first: the first whose test is true is shown.
static bool no_card(const ledpat_state_t *s) { return !s->card_ok; }
static bool no_net(const ledpat_state_t *s) { return !s->net_ok; }
static bool no_clock(const ledpat_state_t *s) { return !s->clock_ok; }
static bool lua(const ledpat_state_t *s) { return s->lua_running; }

static const struct {
    bool (*applies)(const ledpat_state_t *s);
    ledpat_t pat;
} order[] = {
    {no_card, LEDPAT_CARD},
    {no_net, LEDPAT_NET},
    {no_clock, LEDPAT_CLOCK},
    {lua, LEDPAT_LUA},
};

ledpat_t ledpat_pick(const ledpat_state_t *s) {
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if (order[i].applies(s))
            return order[i].pat;
    return LEDPAT_HEARTBEAT;
}

const ledpat_def_t *ledpat_def(ledpat_t p) {
    return (unsigned)p < LEDPAT_COUNT ? &defs[p] : &defs[LEDPAT_HEARTBEAT];
}

void ledpat_start(ledpat_player_t *pl) {
    pl->pat = LEDPAT_HEARTBEAT;
    pl->step = 0;
}

uint32_t ledpat_step(ledpat_player_t *pl, const ledpat_state_t *s, bool *on) {
    const ledpat_def_t *d = ledpat_def(pl->pat);
    if (pl->step >= d->steps)
        pl->step = 0;
    if (pl->step == 0) {
        pl->pat = ledpat_pick(s);
        d = ledpat_def(pl->pat);
    }
    *on = (pl->step % 2) == 0;
    return d->ms[pl->step++];
}
