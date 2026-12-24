// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Text-only loading for scripts (#476, audit F001). Lua doesn't verify bytecode: a binary
// chunk skips the parser, and a crafted one reads and writes outside the Lua stack, in the heap
// core 0 shares. SOS's own loaders (the script, the prompt, require) pass mode "t"; this closes
// the two ways a script could still get at bytecode. Pure Lua C API, so it's tested on the host
// (tests/test_lua_sandbox.c).

#ifndef SOS_LUA_SANDBOX_H
#define SOS_LUA_SANDBOX_H

#include "lua.h"

// After the base and string libraries are open: replace the global `load` with one that loads
// text only (a mode other than "t" gets nil and a message; a binary chunk gets Lua's own "attempt
// to load a binary chunk" error), and remove string.dump.
void lua_sandbox_text_only(lua_State *L);

// Replace the global `getmetatable` with one that gives false for a userdata that has a
// metatable: SOS's own objects (sos.la.floats, a screen, a directory) keep theirs to themselves.
// Tables and strings answer as in Lua.
void lua_sandbox_metatables(lua_State *L);

// Before a coroutine that has ended with an error is closed: let hooks run in it, as Lua's own
// pcall does after an error. Closing it runs the script's __close functions.
void lua_sandbox_hooks_on(lua_State *co);

#endif
