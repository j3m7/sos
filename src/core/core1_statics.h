// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The statics core 1 writes (docs/design/lua-arena.md §5.4), kept together in one linker section,
// .core1_statics, just past .bss (config/ld/section_extra_post_data.incl), so that everything else
// in RAM can be made read-only to core 1 while a task runs (§5.5). A static that code on core 1
// writes while a task runs is marked with one of these macros:
//
//     CORE1_STATIC static bool screen_open;            // the runner's, whatever runs
//     CORE1_STATIC_SCRIPT static bool http_open;       // a script's, whatever its language
//     CORE1_STATIC_LUA static lua_State *main_L;       // Lua's
//     CORE1_STATIC_PYTHON static uint32_t file_at;     // Python's (MicroPython's own: MICROPY_PORT_STATIC)
//
// The section is zero at boot, and an initial value other than 0 is lost without a word: a static
// that needs one gets it when the task starts. Each kind has its own part, which its client clears
// before a task starts (core1_statics_clear()); a new kind adds a macro here and its part to the
// linker script, which can also name whole objects (a runtime's own statics).
//
// Core 0 reads some of these: a bug on core 1 can leave anything in them, so core 0 checks what it
// finds there before it acts on it.

#ifndef SOS_CORE1_STATICS_H
#define SOS_CORE1_STATICS_H

#include <stdint.h>
#include <string.h>

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define CORE1_STATIC __attribute__((section(".core1_statics.runner")))
#define CORE1_STATIC_SCRIPT __attribute__((section(".core1_statics.script")))
#define CORE1_STATIC_LUA __attribute__((section(".core1_statics.lua")))
#define CORE1_STATIC_PYTHON __attribute__((section(".core1_statics.python")))

extern char __core1_statics_start[], __core1_statics_end[];         // the whole, 32-byte aligned
extern char __core1_script_start[], __core1_script_end[];           // every script's
extern char __core1_lua_start[], __core1_lua_end[];                 // Lua's part
extern char __core1_python_start[], __core1_python_end[];           // Python's

// Core 0, with no task: one kind's part back to zero.
static inline void core1_statics_clear(char *start, char *end) {
    memset(start, 0, (uintptr_t)end - (uintptr_t)start);
}
#else                                   // the host's tests: ordinary statics
#define CORE1_STATIC
#define CORE1_STATIC_SCRIPT
#define CORE1_STATIC_LUA
#define CORE1_STATIC_PYTHON
#endif

#endif
