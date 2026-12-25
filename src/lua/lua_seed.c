// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The clock for Lua's seeds (see lua_seed.h). Not one of the Lua sources: lua_port.h's time()
// isn't in effect here.

#include "lua/lua_seed.h"

#include "core/core1_wait.h"

// (Through the runner's call when the script runs without privilege: the timer is not its to read.)
time_t sos_lua_time(time_t *t) {
    time_t now = (time_t)core1_now_us();
    if (t)
        *t = now;
    return now;
}
