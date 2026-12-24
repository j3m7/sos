// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua's panic as a return (see lua_guard.h).

#include "lua/lua_guard.h"

#include <setjmp.h>
#include <string.h>

#include "core/core1_statics.h"

CORE1_STATIC_LUA static jmp_buf landing;
CORE1_STATIC_LUA static char *panic_msg;
CORE1_STATIC_LUA static size_t panic_cap;

// Lua's panic function: the error is on top of the stack. Never returns (Lua would abort()).
static int panic(lua_State *L) {
    const char *m = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
    if (!m)
        m = "error (not a string)";
    if (panic_cap) {
        size_t n = strlen(m);
        if (n >= panic_cap)
            n = panic_cap - 1;
        memcpy(panic_msg, m, n);
        panic_msg[n] = '\0';
    }
    longjmp(landing, 1);
}

bool lua_guard_run(lua_State *L, void (*fn)(lua_State *L, void *ud), void *ud, char *msg,
                   size_t cap) {
    if (cap)
        msg[0] = '\0';
    panic_msg = msg;
    panic_cap = cap;
    lua_CFunction before = lua_atpanic(L, panic);
    if (setjmp(landing)) {
        lua_atpanic(L, before);
        return false;
    }
    fn(L, ud);
    lua_atpanic(L, before);
    return true;
}
