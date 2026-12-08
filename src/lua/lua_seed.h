// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The clock the Lua sources read for their seeds (lua_port.h points their time() here). In Lua 5.5
// every seed comes from luaL_makeseed() (lauxlib.c): the state's string hash seed, which
// lua_core1.c passes to lua_newstate(), math.random's default seed (lmathlib.c) and table.sort's
// pivot (ltablib.c). Those run on core 1, so they read the hardware timer, which both cores read
// without shared state, and not the C library's time(), which the SD card library supplies and
// which writes its own globals on every call.

#ifndef SOS_LUA_SEED_H
#define SOS_LUA_SEED_H

#include <time.h>

// Microseconds since boot (not seconds since 1970: only ever a seed); also into *t if t isn't
// NULL.
time_t sos_lua_time(time_t *t);

#endif
