// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The clock for Lua's seeds (see lua_seed.h). Not one of the Lua sources: lua_port.h's time()
// isn't in effect here.

#include "lua/lua_seed.h"

#include "pico/time.h"

time_t sos_lua_time(time_t *t) {
    time_t now = (time_t)time_us_64();
    if (t)
        *t = now;
    return now;
}
