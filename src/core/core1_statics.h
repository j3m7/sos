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
//
// Two more marks, for a task that runs without privilege (docs/design/script-box.md §3, §4), which
// reaches only what is in a region of its own:
//
//     CORE1_READS script_job_t script_job;             // core 0 writes it, the task reads it
//     CORE1_PRIV static box_regs_t *volatile current;  // privileged code on core 1 believes it
//
// CORE1_READS puts a static into the span a task may read and never write, .core1_reads, beside
// most of the code that runs from RAM (config/ld/section_default_data.incl). It is part of .data, so
// an initial value is kept. CORE1_PRIV puts one into .core1_priv, which lies just before the
// statics core 1 writes and is in no region of such a task's: zero at boot like them, and never
// cleared between tasks. Only the Plus 2 W has the two; elsewhere the marks do nothing.
// cmake/core1-reads.cmake checks after every link that the script side keeps to its two places.

#ifndef SOS_CORE1_STATICS_H
#define SOS_CORE1_STATICS_H

#include <stdint.h>
#include <string.h>

#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define CORE1_STATIC __attribute__((section(".core1_statics.runner")))
#define CORE1_STATIC_SCRIPT __attribute__((section(".core1_statics.script")))
#define CORE1_STATIC_LUA __attribute__((section(".core1_statics.lua")))
#define CORE1_STATIC_PYTHON __attribute__((section(".core1_statics.python")))
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define CORE1_READS __attribute__((section(".core1_reads")))
#define CORE1_PRIV __attribute__((section(".core1_priv")))
#define CORE1_HAS_PRIV 1
// Code of core 1's that every call of a task goes through, in RAM: `ret CORE1_FAST(name)(args)`. In flash it
// was out of the cache at each call, and core 0 waited while it was read (docs/design/scripts-beside-programs.md §10).
#define CORE1_FAST(name) __attribute__((section(".time_critical." #name))) name
extern char __core1_reads_start[], __core1_reads_end[];             // 32-byte aligned, RAM code first
extern char __core1_reads_data[];       // Plus 2 W: where the code ends and the statics begin, 32-byte aligned
extern char __core1_priv_start[];                                   // 32-byte aligned; ends where the statics start
#else
#define CORE1_FAST(name) name
#define CORE1_READS
#define CORE1_PRIV
#endif

extern char __core1_statics_start[], __core1_statics_end[];         // the whole, 32-byte aligned
extern char __core1_common_start[], __core1_common_end[];           // the runner's and every script's, 32-byte aligned
extern char __core1_script_start[], __core1_script_end[];           // every script's
extern char __core1_lua_start[], __core1_lua_end[];                 // Lua's part
extern char __core1_python_start[], __core1_python_end[];           // Python's

// Core 0, with no task: one kind's part back to zero.
static inline void core1_statics_clear(char *start, char *end) {
    memset(start, 0, (uintptr_t)end - (uintptr_t)start);
}

// Core 0, before a script starts: every script's part and each language's, whichever starts. The last
// script may have been in the other language, and what it left is not this one's to read.
static inline void core1_statics_clear_scripts(void) {
    core1_statics_clear(__core1_script_start, __core1_script_end);
    core1_statics_clear(__core1_lua_start, __core1_lua_end);
    core1_statics_clear(__core1_python_start, __core1_python_end);
}
#else                                   // the host's tests: ordinary statics
#define CORE1_STATIC
#define CORE1_STATIC_SCRIPT
#define CORE1_STATIC_LUA
#define CORE1_STATIC_PYTHON
#define CORE1_FAST(name) name
#define CORE1_PRIV
#define CORE1_READS
#endif

#endif
