// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.http's response headers as a Lua table (lua_core1.c's push_headers): pure, so the host
// tests run it with a real Lua state.

#ifndef SOS_LUA_HEADERS_H
#define SOS_LUA_HEADERS_H

#include <stddef.h>

#include "lua.h"

// Push a table of the headers in `s` (len bytes of "name:value\n" records, as core 0 stores
// them: src/net/http_msg.c). A repeated header's values are joined with ", ". It stops at a
// record without its newline (a cut last line) or without a colon: what came before stays.
void lua_push_headers(lua_State *L, const char *s, size_t len);

#endif
