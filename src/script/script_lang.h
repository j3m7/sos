// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What core 0 has to know about a language to run its scripts on core 1 (docs/design/micropython.md
// §3). script_host.c does the rest for every language alike: whether a start is allowed and as whom
// the script runs, its requests, its output, its prompt and its stop.

#ifndef SOS_SCRIPT_LANG_H
#define SOS_SCRIPT_LANG_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1.h"
#include "core/core1_mem.h"
#include "core/memlimit.h"

// Why a script of any language doesn't start for want of memory (`admit`, below).
#define SCRIPT_START_REFUSED "not enough free memory to start a script (mem shows it)"
#define SCRIPT_START_REFUSED_PSRAM "not enough free PSRAM to start a script in it (mem shows it)"

typedef struct {
    const char *name;                   // the command, the tag of its messages, and its gate
                                        // (/sys/bin/<name>, files/stage.h): "lua". Without a gate
                                        // in stage.c's table nobody can start it
    const char *title;                  // in a sentence: "Lua"
    const char *code_opt;               // the option in front of code on the command line: "-e"
    const core1_kind_t *kind;           // its task on core 1
    char *statics, *statics_end;        // its part of core 1's statics, cleared before a start
    // The most a script may allocate without `-m`: in SRAM, and in PSRAM.
    memlimit_t limit, limit_psram;
    // The memory a script with this limit needs of the runner; whether there is room for it now
    // (NULL, or why not); and where the requests' payload (SCRIPT_REQ_DATA bytes) and the output
    // ring (SCRIPT_OUT_SIZE) are in it.
    core1_mem_want_t (*want)(uint32_t limit, bool psram);
    const char *(*admit)(uint32_t limit, bool psram);
    uint8_t *(*req_data)(const core1_mem_t *mem);
    char *(*out_buf)(const core1_mem_t *mem);
    // The prompt: what it says first ("Lua 5.5.0"), and the characters of a name Tab completes. NULL, both:
    // the language has none, and its command typed alone says how to use it.
    const char *release;
    const char *name_chars;
} script_lang_t;

#endif
