// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// core/core1_statics.h for a host program that has core 1's statics in sections of their own, as the
// board has: the fake core 1 (fake_core1.h) may write all of them.

#ifndef SOS_CORE1_STATICS_H
#define SOS_CORE1_STATICS_H

#include <stdint.h>
#include <string.h>

#define CORE1_STATIC __attribute__((section("core1_runner")))
#define CORE1_STATIC_SCRIPT __attribute__((section("core1_script")))
#define CORE1_STATIC_LUA __attribute__((section("core1_lua")))
#define CORE1_READS                     // core 0's, which core 1 only reads: ordinary statics here
#define CORE1_PRIV

// The linker's names for a section's ends.
extern char __core1_script_start[] __asm__("__start_core1_script");
extern char __core1_script_end[] __asm__("__stop_core1_script");
extern char __core1_lua_start[] __asm__("__start_core1_lua");
extern char __core1_lua_end[] __asm__("__stop_core1_lua");

static inline void core1_statics_clear(char *start, char *end) {
    memset(start, 0, (uintptr_t)end - (uintptr_t)start);
}

static inline void core1_statics_clear_scripts(void) {     // every script's part and each language's
    core1_statics_clear(__core1_script_start, __core1_script_end);
    core1_statics_clear(__core1_lua_start, __core1_lua_end);
}

#endif
