// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua's `os` for scripts, on core 1, as the Lua manual has it. What differs: os.date and os.time read the
// board's time zone and raise while the clock isn't set; os.getenv knows HOME and USER; os.setlocale has only
// "C"; os.execute runs nothing. os.rename replaces a file in one step. A file the
// script has open can't be removed, nor renamed if it is open to write (SOS_EBUSY).

#ifndef SOS_LUA_OS_H
#define SOS_LUA_OS_H

#include <stdint.h>

#include "lua.h"

typedef struct {
    void (*stopped)(lua_State *L);                  // raises if the script is asked to stop
    int (*leave)(lua_State *L, int status);         // os.exit: raises what no pcall of the script keeps
    uint64_t (*ran_us)(void);                       // how long the script has run
} lua_os_ops_t;

void lua_os_push(lua_State *L, const lua_os_ops_t *ops);    // `ops` stays

#endif
