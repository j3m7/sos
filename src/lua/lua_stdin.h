// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.stdin (#336): what is piped into a script (`<command> | lua <file>`). Core 1's read comes
// from lua_core1.c (a request to core 0, which reads the pipe from the script's job step); this
// builds the table around it, with lines() written in Lua over it. Pure Lua C API, so it's tested
// on the host with a fake read (tests/test_lua_stdin.c).

#ifndef SOS_LUA_STDIN_H
#define SOS_LUA_STDIN_H

#include <stddef.h>
#include <stdint.h>

#include "lua.h"
#include "script/script_bridge.h"

// Push the sos.stdin table: {read = read, lines = <an iterator factory over read>}.
//   read([n]): up to n bytes (1 to 4096), as soon as there are any; nil at the end; nil and a
//              message when the input failed.
//   lines():   an iterator over the lines, each without its "\n" (a "\r" before it is kept); a
//              last line without "\n" counts; a failed input raises its message as an error,
//              so a loop never ends as if the data were complete.
void lua_stdin_push(lua_State *L, lua_CFunction read);

// sos.lines(path) (#698): push a function that returns an iterator over a file's lines, by the
// rules of lines() above, read in chunks through chunk(path, offset, id, stamp) -> bytes (""
// at the end) and the file's mark as two integers (lua_mark_push()), or nil and why
// (lua_core1.c, over script_held_read_id()); each chunk carries the previous one's mark. Memory
// stays at about one chunk plus one line: a line longer than LUA_LINE_CAP bytes raises. So does
// a failed read, and a file replaced, cut or rewritten in place between chunks (the read says
// so), never a splice.
#define LUA_LINE_CAP 16384
void lua_lines_push(lua_State *L, lua_CFunction chunk);

// sos.read (#698): push read(path [, offset [, n]]): whole(path) without an offset; else up to
// n bytes (at most and by default LUA_READ_RANGE_MAX) from `offset`, "" at or past the end, nil
// and why on failure, all from one file. Offsets stop at 4 GiB - 1. The range is read through
// chunk(): the bytes at `offset` (*len 0 at the end; LUA_READ_CHUNK unless at the end) checked
// against *mark (the previous chunk's; the first's: SCRIPT_MARK_FRESH), which it sets to this
// chunk's, returning
// 0; or, failed, it pushes nil and why and returns -1 (it may raise, as Ctrl-C does). The bytes
// go straight into one n-byte buffer, so a range takes at most twice n of the script's memory
// (128 KB): no pieces.
#define LUA_READ_RANGE_MAX 32768
#define LUA_READ_CHUNK 4096
typedef int (*lua_read_chunk_fn)(lua_State *L, uint32_t offset, script_file_mark_t *mark,
                                 const char **data, size_t *len);
void lua_read_push(lua_State *L, lua_CFunction whole, lua_read_chunk_fn chunk);

// A file's mark (script_file_mark_t) as sos.lines carries it between chunks: two integers, the
// identity (ino | gen << 32) and the stamp (size | mtime << 32). lua_mark_check() reads them at
// `arg` and `arg` + 1 (the stamp may be absent: 0).
void lua_mark_push(lua_State *L, const script_file_mark_t *mark);
script_file_mark_t lua_mark_check(lua_State *L, int arg);

#endif
