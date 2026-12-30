// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The package library: `require` and the table `package`, in place of Lua's loadlib.c.

#ifndef SOS_LUA_PACKAGE_H
#define SOS_LUA_PACKAGE_H

#include "lua.h"

// Opens it as luaopen_package() does, for luaL_requiref(). package.searchers holds the searcher of
// package.preload alone, and there is no loadlib or searchpath: the caller adds those that read files.
int lua_package_open(lua_State *L);

#endif
