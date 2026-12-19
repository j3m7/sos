// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.la: dense linear algebra on Lua tables, for scripts that solve large systems (lua_la.c).

#ifndef SOS_LUA_LA_H
#define SOS_LUA_LA_H

struct lua_State;

// Push the sos.la table.
void lua_la_push(struct lua_State *L);

#endif
