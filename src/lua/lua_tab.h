// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The table library's stop check: included ahead of Lua's ltablib.c, and of nothing else, on the
// compiler's command line (CMakeLists.txt). Its loops read every element with lua_geti(), so
// Ctrl-C and `core1 stop` end table.move, insert, remove, concat and sort as they end a loop.
// lua.h declares the function with its name in parentheses, so the macro leaves that alone.

#ifndef SOS_LUA_TAB_H
#define SOS_LUA_TAB_H

struct lua_State;

void sos_lua_match_tick(struct lua_State *L);   // lua_core1.c; lua_port.h has it for the Lua sources

#define SOS_TAB_TICK    1024            // elements between two checks

// lua_geti(), and every SOS_TAB_TICK calls sos_lua_match_tick().
int sos_lua_tab_geti(struct lua_State *L, int idx, long long n);
#define lua_geti(L, idx, n)     sos_lua_tab_geti((L), (idx), (n))

#endif
