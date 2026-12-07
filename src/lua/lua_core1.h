// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Starting the Lua interpreter on core 1 (see src/lua/lua_core1.c).

#ifndef SOS_LUA_CORE1_H
#define SOS_LUA_CORE1_H

#include <stdbool.h>
#include <stddef.h>

#define LUA_CORE1_STACK (32 * 1024)     // core 1's stack while it runs Lua (from the heap)
#define LUA_CORE1_PARK_S 30             // idle seconds after a script before core 1 is parked

// Launch core 1 (allocating its stack from the heap) if it isn't up; true if it's running.
// The stack is the only cost of an idle core 1, so lua_host_poll() parks it again
// (lua_core1_stop()) once no script has run for LUA_CORE1_PARK_S (#657).
bool lua_core1_start(void);
// Is core 1 up (its stack allocated)?
bool lua_core1_up(void);
// Park core 1: a hard reset of the core and its stack given back to the heap. Only while the job
// state is LJ_IDLE: core 1 is then in (or heading for) its wait loop and holds nothing. A flash
// write afterwards doesn't wait for it: the SDK's reset clears core 1's lockout status, and the
// next launch registers it again.
void lua_core1_stop(void);

// Deepest use of core 1's stack by the running or last script, in bytes; 0 before the first.
// Kept while core 1 is parked.
size_t lua_core1_stack_peak(void);

#ifdef SOS_TEST_COMMANDS
// `psram test` and `psram load` (core/psramtest_board.c) run their own loops on core 1 while it is
// parked: lent, lua_core1_start() refuses, so no script starts on top of them.
void lua_core1_lend(bool on);
bool lua_core1_lent(void);
#endif

#endif
