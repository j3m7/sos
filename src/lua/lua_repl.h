// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One line at the Lua prompt (`lua` alone): run on core 1, in the session's Lua state. Uses only
// the Lua C API and sos_lua_write(), so it's tested on the host with a real Lua state.

#ifndef SOS_LUA_REPL_H
#define SOS_LUA_REPL_H

#include <stdbool.h>

#include "lua.h"

// Run `line`. As in the standard `lua` program: a first line is tried as an expression
// ("return <line>") so its values are printed (by `print`, print()'s rules); a statement that
// isn't finished yet (a syntax error at "<eof>") waits for more lines; errors are printed and the
// session goes on. `stopping` (Ctrl-C, os.exit) is read when an error is to be printed: a line being
// stopped isn't news, so its error isn't printed.
//
// Stack on entry and on return: 1 = the message handler, 2 = the unfinished statement so far
// (nil: none). Everything the line takes, its text included, is allocated under lua_pcall: when
// memory runs out (the script's limit, or the heap's reserve), the line says "not enough memory"
// and the session goes on, with the unfinished statement dropped. Returns true if the statement
// goes on in the next line.
bool lua_repl_line(lua_State *L, const char *line, lua_CFunction print,
                   bool (*stopping)(void));

#endif
