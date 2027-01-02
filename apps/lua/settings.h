// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the program `lua` sets of Lua's own build settings: build.sh has every file of Lua include this first. Lua's files themselves are
// upstream's, unchanged. README.md, "How it is built", has the reasons and the measurements.
#ifndef SOS_LUA_SETTINGS_H
#define SOS_LUA_SETTINGS_H

// Nested calls through C: 200 in Lua as it comes. A multiple of 10, as Lua adds a tenth for handling the error. Goes with STACK in build.sh.
#ifndef LUAI_MAXCCALLS
#define LUAI_MAXCCALLS 60
#endif

// Where `require` looks: the places of the firmware's Lua (src/lua/lua_port.h). No C modules: nothing could load them.
#define LUA_PATH_DEFAULT "/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua"
#define LUA_CPATH_DEFAULT ""

// With something piped in, `lua` runs it. ISO C can't ask, so Lua as it comes would open its prompt.
#include <unistd.h>
#define lua_stdin_is_tty() isatty(0)

// os.execute(): no shell. Lua's own hook, as it has it for iOS, but with an errno: the answer is then nil, "Function not implemented", 38.
#define l_system(cmd) ((cmd) == NULL ? 0 : (errno = ENOSYS, -1))

// How lua.c opens the libraries, in a function where argv and script are at hand: start.c does that, and sets what `lua` has on SOS.
struct lua_State;
void sos_lua_open(struct lua_State *L, char **argv, int script);
#define luai_openlibs(L) sos_lua_open(L, argv, script)

#endif
