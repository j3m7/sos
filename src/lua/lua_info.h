// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's reading of the records a table comes in from core 0 (script/script_info.h).

#ifndef SOS_LUA_INFO_H
#define SOS_LUA_INFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "script/script_info.h"

struct lua_State;

// Push the records in buf[0..len) as one table. Returns false, with nothing pushed, if they
// aren't well formed (cut short, an unknown type, unbalanced or too deep tables).
bool lua_info_push(struct lua_State *L, const uint8_t *buf, size_t len);

#endif
