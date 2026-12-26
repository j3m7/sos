// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Platform hooks for the Lua sources (force-included when they're compiled, see CMakeLists.txt).
// Lua runs on core 1, where stdio isn't usable: its own output goes through SOS's print().

#ifndef SOS_LUA_PORT_H
#define SOS_LUA_PORT_H

#include <stddef.h>

#include "core/cardpaths.h"

void sos_lua_write(const char *s, size_t len);     // src/lua/lua_core1.c: the script's output

#define lua_writestring(s, l)           sos_lua_write((s), (l))
#define lua_writeline()                 sos_lua_write("\n", 1)
#define lua_writestringerror(s, p)      ((void)(s), (void)(p))  // errors are returned instead

#define lua_getlocaledecpoint()         '.'

// Numerals to floats (luaconf.h's lua_str2number and lua_strx2number are strtod): only up to
// LUA_NUMERAL_MAX characters (lua_numeral.h). A longer text isn't a number, and a longer numeral in
// source code is "malformed number". stdlib.h's prototype, included after this, then declares
// sos_lua_strtod, the same signature.
#include "lua/lua_numeral.h"
#define strtod                          sos_lua_strtod

// The seeds' clock (state hash seed, math.random's default seed, table.sort's pivot): the
// hardware timer, not the C library's time() (lua_seed.h). <time.h> comes first, so its prototype
// keeps the real name; a function-like macro, so a field named time is left alone.
// Its value is only ever a seed (microseconds since boot), never a calendar time: if loslib.c is
// ever added to the Lua sources, its os.time and os.date must not read this time().
#include "lua/lua_seed.h"
#define time(t)                         sos_lua_time(t)

// The environment: a board has none, and the C library's getenv() reads its own state in core 0's
// memory, which a script without privilege may not (docs/design/script-box.md §4). loadlib.c asks
// for LUA_PATH and LUA_CPATH when a state opens: the defaults below are the answer. <stdlib.h>
// first, so its prototype keeps the real name. (os.getenv is SOS's own, lua_os.c.)
#include <stdlib.h>
#define getenv(name)                    ((void)(name), (char *)NULL)

// Nested C calls: each pcall, callback from C (string.gsub, table.sort, load), metamethod,
// coroutine and parser nesting level uses core 1's C stack (32 KB, CORE1_STACK). Plain
// Lua-to-Lua calls don't count. Measured per level on the board (`mem` after a script):
// string.gsub callback 1168 bytes, __tostring via string.format 968, pcall 520, coroutine 456,
// __index function 200, parser 128. A script starts at ~1.8 KB, and the traceback built at the
// deepest point takes ~1.6 KB more. 20 levels of the worst path, plus the 10% Lua allows while
// handling the overflow (20 / 10 * 11 = 22: keep it a multiple of 10, or integer division
// leaves no room and the traceback fails with "error in error handling"), stay under ~29 KB.
// The earlier 120 (Lua's default is 200) faulted the stack guard and reset the board instead of
// raising "C stack overflow". An error within a few levels of the limit can leave the traceback
// handler no room: Lua then reports "error in error handling", which src/lua/lua_core1.c reports
// as a C stack overflow.
#define LUAI_MAXCCALLS                  20

// The pattern matcher's own recursion (lstrlib.c's match/max_expand, one level per pattern item
// it backtracks over) doesn't count toward LUAI_MAXCCALLS; lstrlib.c limits it with MAXCCALLS,
// 200 by default. Measured with -fstack-usage (#505): 48 bytes a level at -Og (match 24 +
// max_expand 24), 40 at -O2, 32 at -Os, so 200 levels take ~9.6 KB, more than the ~9.2 KB left
// at the deepest path LUAI_MAXCCALLS allows (32 KB - 1.8 KB - 18 x 1168 B): a pattern like
// ("a*"):rep(199) .. "b" inside nested gsub callbacks reset the board. 40 levels (~1.9 KB)
// keep every real pattern working; beyond them the matcher raises "pattern too complex".
#define MAXCCALLS                       40

// require: modules come from the SD card (see src/lua/lua_core1.c, which replaces the file
// searchers). "./" is the shell's working directory, as for other script paths. No C modules.
#define LUA_PATH_DEFAULT                CARD_LUA_LIB "/?.lua;" CARD_LUA_LIB "/?/init.lua;./?.lua;./?/init.lua"
#define LUA_CPATH_DEFAULT               ""

// The pattern matcher's stop check (src/lua/lstrlib_sos.c, #483): called every 1024 steps of
// its match(), it does what the count hook does (lua_core1.c). A heartbeat for `health`'s
// core1 check only, not progress for core 0's watchdog.
struct lua_State;
void sos_lua_match_tick(struct lua_State *L);

// The stop check's tick (src/lua/lua_core1.c, #1431) sets a hook on the thread the VM runs, so
// it follows coroutines: lcorolib.c's resume and close go through these (SOS_LUA_COROLIB is
// defined for that file only, in CMakeLists.txt). lua.h declares the functions with their names
// in parentheses, so these function-like macros leave the declarations alone. ldo.c and
// lstate.c, which define them, don't see the macros.
int sos_lua_resume(struct lua_State *co, struct lua_State *from, int nargs, int *nresults);
int sos_lua_closethread(struct lua_State *co, struct lua_State *from);
// lua_resume() calls this once its checks are past, just before it runs the coroutine (ldo.c).
void sos_lua_resuming(struct lua_State *co);
#define luai_userstateresume(L, n)      sos_lua_resuming(L)
#ifdef SOS_LUA_COROLIB
#define lua_resume(co, from, n, r)      sos_lua_resume((co), (from), (n), (r))
#define lua_closethread(co, from)       sos_lua_closethread((co), (from))
#endif

// lua_close() calls this after its last Lua code and before it frees the state: the tick stops
// setting hooks on it (src/lua/lua_core1.c).
void sos_lua_closing(struct lua_State *L);
#define luai_userstateclose(L)          sos_lua_closing(L)

// An integer's text without snprintf (lua_inttext.h). luaconf.h defines the macro whatever was
// defined before it, so it comes in here first; last in this file, as it reads settings from above.
#include "luaconf.h"
#include "lua/lua_inttext.h"
#undef lua_integer2str
#define lua_integer2str(s, sz, n)       ((void)(sz), sos_lua_inttext((s), (n)))

#endif
