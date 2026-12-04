// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A Lua error raised outside any protected call (lua_pcall) ends in Lua's panic, and then in
// abort(). lua_guard_run() turns that into a return, so the job ends with a message and the
// state can still be closed. Uses only the Lua C API and setjmp, so it's tested on the host.

#ifndef SOS_LUA_GUARD_H
#define SOS_LUA_GUARD_H

#include <stdbool.h>
#include <stddef.h>

#include "lua.h"

// Run fn(L, ud). Returns true if it returned; false if an error was raised outside any protected
// call meanwhile, with the error's message (or "error (not a string)") copied into msg (cap
// bytes, cut to fit, always terminated). After false, L's thread has been reset by Lua (its
// stack holds the error only) and lua_close(L) is the thing to do with it. fn must not keep
// anything on the C stack that needs undoing: it's left by longjmp. Not reentrant: one guarded
// run at a time (core 1 runs one job).
bool lua_guard_run(lua_State *L, void (*fn)(lua_State *L, void *ud), void *ud, char *msg,
                   size_t cap);

#endif
