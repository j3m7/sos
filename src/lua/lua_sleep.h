// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.sleep(ms)'s deadline (#897, the user's decision of 2026-12-05: any length is honoured). The
// clock is microseconds in 64 bits, so ms as Lua's 64-bit integer is never cut to 32 bits (which
// woke a sleep of 2^32 ms, about 49.7 days, at once). A sleep past the clock's end waits for its
// end, about 584,000 years from boot. Header-only, so it is tested on the host.

#ifndef SOS_LUA_SLEEP_H
#define SOS_LUA_SLEEP_H

#include <stdint.h>

// The time_us_64() to sleep until: `ms` after `now_us`; 0 or less: now.
static inline uint64_t lua_sleep_until(uint64_t now_us, int64_t ms) {
    if (ms <= 0)
        return now_us;
    uint64_t room_ms = (UINT64_MAX - now_us) / 1000;
    return (uint64_t)ms > room_ms ? UINT64_MAX : now_us + (uint64_t)ms * 1000;
}

#endif
