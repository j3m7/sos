// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See restart.h.

#include "core/restart.h"

#include <stddef.h>
#include <stdint.h>

#include "pico/stdlib.h"

#include "core/wdog.h"
#include "ssh/sshd.h"

#define CLOSE_POLL_MS 5

static void (*wanted)(void);

void restart_request(void (*how)(void)) {
    if (!wanted)
        wanted = how;
}

bool restart_pending(void) {
    return wanted != NULL;
}

void restart_poll(void (*tunnel)(void)) {
    if (!wanted)
        return;
    uint64_t until = time_us_64() + RESTART_CLOSE_US;
    sshd_end_all("the board is restarting");
    while (sshd_ending() && time_us_64() < until) {
        wdog_feed();
        if (tunnel)
            tunnel();
        sleep_ms(CLOSE_POLL_MS);
    }
    wdog_feed();
    wanted();
    wanted = NULL;
}
