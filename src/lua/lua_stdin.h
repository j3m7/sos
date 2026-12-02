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

// sos.lines(path) (#698): push a function that returns an iterator over a file's lines, by the
// rules of lines() above, read in chunks through chunk(path, offset, id) -> bytes ("" at the
// end) and the file's identity, or nil and why (lua_core1.c, over lua_held_read_id()). Memory
// stays at about one chunk plus one line: a line longer than LUA_LINE_CAP bytes raises. So does
// a failed read, and a file replaced or cut between chunks (the read says so), never a splice.
#define LUA_LINE_CAP 16384
void lua_lines_push(lua_State *L, lua_CFunction chunk);

// sos.read (#698): push read(path [, offset [, n]]): whole(path) without an offset; else up to
// n bytes (at most and by default LUA_READ_RANGE_MAX) from `offset`, "" at or past the end, nil
// and why on failure, read through chunk() (above), all from one file. Offsets stop at 4 GiB - 1.
#define LUA_READ_RANGE_MAX 65536
void lua_read_push(lua_State *L, lua_CFunction whole, lua_CFunction chunk);

#endif
