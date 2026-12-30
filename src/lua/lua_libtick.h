// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The stop check in the loops of two libraries: included ahead of ltablib.c on the compiler's
// command line (CMakeLists.txt), by lua_package.c, and by nothing else. The table
// library's loops read every element with lua_geti(), and require() every searcher with
// lua_rawgeti(), so Ctrl-C and `kill` end them as they end a script's own loop. lua.h
// declares both functions with their names in parentheses, so the macros leave those alone.

#ifndef SOS_LUA_LIBTICK_H
#define SOS_LUA_LIBTICK_H

struct lua_State;

#ifndef SOS_LUA_PORT_H                  // which has it too
void sos_lua_match_tick(struct lua_State *L);   // lua_core1.c
#endif

#define SOS_GETI_TICK   1024            // elements between two checks

// lua_geti(), and every SOS_GETI_TICK calls sos_lua_match_tick().
int sos_lua_lib_geti(struct lua_State *L, int idx, long long n);
#define lua_geti(L, idx, n)     sos_lua_lib_geti((L), (idx), (n))

// lua_rawgeti(), and sos_lua_match_tick() every time.
int sos_lua_lib_rawgeti(struct lua_State *L, int idx, long long n);
#define lua_rawgeti(L, idx, n)  sos_lua_lib_rawgeti((L), (idx), (n))

#endif
