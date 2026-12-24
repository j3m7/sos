// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a script started from a file is given before its first line: the words after its name
// (`lua <file> <arg>...`, #1135) and its own directory on package.path (#1141). Core 0 packs the
// words when the job starts (script_host.c); core 1 unpacks them in the script's state
// (lua_core1.c). Plain C and the Lua C API, so it's tested on the host (tests/test_lua_script.c).

#ifndef SOS_LUA_SCRIPT_H
#define SOS_LUA_SCRIPT_H

#include <stddef.h>

#include "lua.h"

// Pack `n` words into `buf`, each with its NUL ("a\0b c\0\0" for {"a", "b c", ""}), and return
// the bytes that takes: 0 for no words. With `buf` NULL it only counts.
size_t lua_script_pack(char *buf, int n, char *const *words);

// The words of a packed block (`len` bytes, as lua_script_pack() made it), for the script:
//   - the global `arg`: arg[0] is `path` (the script, as it was resolved), arg[1] ... the words;
//   - pushed on the stack in order, for the main chunk's `...`.
// Returns how many it pushed. All strings, an empty word included. Allocates, so it can raise
// "not enough memory": call it under lua_pcall.
int lua_script_args(lua_State *L, const char *path, const char *args, size_t len);

// Put the script's places first in package.path, in this order, before what it had (the
// card's /var/lua/lib and "./"):
//   - the directory of the script at `path` (absolute): "<dir>/?.lua;<dir>/?/init.lua", so a
//     program finds the modules beside it wherever it was started from, and its own module wins
//     over a shared one of the same name. Left out when the directory's name holds a '?' or a
//     ';', which a package.path template can't express, and when `path` is NULL (`lua -e`, the
//     prompt);
//   - a user's modules, when `home` is their home directory ("/home/<name>", NULL or "" for
//     none: root's scripts, "nobody"'s, a home that isn't the user's): "<home>/lib/?.lua;
//     <home>/lib/?/init.lua" (docs/design/run-by-name.md §7). Left out for a '?' or ';' in it.
// Nothing is changed when package.path isn't a string. Allocates: call it under lua_pcall.
void lua_script_path(lua_State *L, const char *path, const char *home);

// Load the text of a script file (`len` bytes at `src`, named `chunk` in messages: "@<path>") as
// text, never precompiled, as luaL_loadbufferx() does, and the same results. Unlike
// luaL_loadfilex() that one doesn't skip a first line starting with '#', so a file starting with
// "#!" (a script run by its name, docs/design/run-by-name.md §4) is loaded with the line made a
// comment: "--" in place of its '#', read from the text with no copy of it, so every line keeps
// its number. Only "#!": a first line "#[[" would become "--[[", a long comment that swallows
// the code. Allocates: call it under lua_pcall.
int lua_script_load(lua_State *L, const char *src, size_t len, const char *chunk);

// Run the script whose chunk is on top of the stack, loaded from `path`: lua_script_path() (with
// `home`), then lua_script_args(), then the chunk with the words as its `...` and no results,
// under lua_pcall with the message handler at stack index `msgh` (0: none). Returns lua_pcall's
// status: LUA_OK with the chunk and the words gone, else the error on top (the chunk never ran
// when giving it its words failed).
int lua_script_call(lua_State *L, const char *path, const char *args, size_t len, const char *home,
                    int msgh);

#endif
