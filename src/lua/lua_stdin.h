// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.stdin (#336): what is piped into a script (`<command> | lua <file>`). Core 1's read comes
// from lua_core1.c (a request to core 0, which reads the pipe from the script's job step); this
// builds the table around it, with lines() written in Lua over it. Pure Lua C API, so it's tested
// on the host with a fake read (tests/test_lua_stdin.c).

#ifndef SOS_LUA_STDIN_H
#define SOS_LUA_STDIN_H

#include "lua.h"

// Push the sos.stdin table: {read = read, lines = <an iterator factory over read>}.
//   read([n]): up to n bytes (1 to 4096), as soon as there are any; nil at the end; nil and a
//              message when the input failed.
//   lines():   an iterator over the lines, each without its "\n" (a "\r" before it is kept); a
//              last line without "\n" counts; a failed input raises its message as an error,
//              so a loop never ends as if the data were complete.
void lua_stdin_push(lua_State *L, lua_CFunction read);

#endif
