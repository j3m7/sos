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
#include <stdint.h>

#include "lua.h"

#include "script/script_bridge.h"

// `stopped` raises if the script is asked to stop.
void lua_file_push(lua_State *L, void (*stopped)(lua_State *L));

// What `os` and `lfs` share with it, after lua_file_push().
void lua_file_stopped(lua_State *L);
// The argument, a path, which holds no NUL byte.
const char *lua_file_name(lua_State *L, int arg);
// `name` made absolute: NULL, or why not and the error's number. No name at all is no file, not the directory.
const char *lua_file_path(char path[SCRIPT_REQ_PATH_MAX], const char *name, int32_t *e);
// A call on what `path` (or two) names: its value or, false, the error's number. If that is in use, the files
// the script lost hold of are closed, and it is tried again. An answer's data is in script_job.data.
bool lua_file_ask(lua_State *L, uint32_t number, uint32_t a, const char *path, size_t len, int32_t *value);

// Closes the files whose handles are gone, after a collection: whether there was one.
bool lua_file_close_lost(lua_State *L);

// The script is over, but its state still there: writes what the open files hold. False: the first failure
// is in `why`, or one that a <close> variable had while another error was on its way (os.exit's too).
bool lua_file_end(lua_State *L, char *why, size_t cap);

#endif
