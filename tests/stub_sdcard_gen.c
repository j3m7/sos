// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card files/stage.c checks it is still on (#446): for host tests that link stage.c without a
// card model, a mounted card that never changes. Weak, so a test can act out a pull (test_stage).

#include <stdbool.h>
#include <stdint.h>

#include "files/sdcard.h"

__attribute__((weak)) bool sdcard_mounted(void) {
    return true;
}

__attribute__((weak)) uint32_t sdcard_generation(void) {
    return 1;
}

// The files holds (files/holds.h) as files.c counts them, for stage.c, script_held.c and mail (#849):
// weak, so a test with its own keeps it. stub_holders: the holds that count now (taken on the
// mounted card, not given back); stub_bad_releases: releases of a hold that counted when
// nothing was held, i.e. given back twice (the count would have gone below 0).
#include "files/holds.h"

int stub_holders, stub_bad_releases;
static uint32_t stub_hold_card;

static void stub_follow_card(void) {
    if (stub_hold_card != sdcard_generation()) {
        stub_hold_card = sdcard_generation();
        stub_holders = 0;
    }
    if (!sdcard_mounted())
        stub_holders = 0;
}

__attribute__((weak)) files_hold_t files_hold(void) {
    stub_follow_card();
    stub_holders++;
    return stub_hold_card;
}

__attribute__((weak)) void files_release(files_hold_t hold) {
    stub_follow_card();
    if (hold != stub_hold_card || !sdcard_mounted())
        return;                             // an older card's, or none is in: changes nothing
    if (stub_holders > 0)
        stub_holders--;
    else
        stub_bad_releases++;
}
