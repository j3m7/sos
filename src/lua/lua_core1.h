// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The Lua interpreter as a task kind of the core 1 runner (core/core1.h): script_host.c starts each
// script and the prompt with core1_start(&lua_kind, NULL), after it has filled script_job
// (script/script_bridge.h). Its entry is in src/lua/lua_core1.c.

#ifndef SOS_LUA_CORE1_H
#define SOS_LUA_CORE1_H

#include "core/core1.h"

extern const core1_kind_t lua_kind;

#endif
