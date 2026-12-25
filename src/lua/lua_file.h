// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua's `io`, on core 1, without popen and tmpfile: files a script keeps open, and its input and output. The
// input is what is piped into it, or else lines the person at its shell types. io.stderr goes where io.stdout
// does. The calls for files are
// script_call()'s (script/script_core1.h): core 0 checks the rights at each and closes what is left.
//
// A handle has a buffer in the script's memory. One the script lost hold of is only marked by its finaliser,
// which must make no request; what it holds is written, and the file closed, at the next io.open() or the end.

#ifndef SOS_LUA_FILE_H
#define SOS_LUA_FILE_H

#include <stdbool.h>
#include <stddef.h>

#include "lua.h"

// `stopped` raises if the script is asked to stop.
void lua_file_push(lua_State *L, void (*stopped)(lua_State *L));

// Closes the files whose handles are gone, after a collection: whether there was one.
bool lua_file_close_lost(lua_State *L);

// The script is over, but its state still there: writes what the open files hold. False: the first failure
// is in `why`, or one that a <close> variable had while another error was on its way (os.exit's too).
bool lua_file_end(lua_State *L, char *why, size_t cap);

#endif
