// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.input (#1138): a script asks the person at the shell that started it for a line. Core 1's
// side of the question is a request to core 0 (lua_core1.c), which poses it in that shell as one
// of the shell's own questions (script_host.c); this is the Lua function around the request: its
// argument, the prompt as the shell may show it, and what the script gets back. Pure Lua C API,
// so it's tested on the host with a fake question (tests/test_lua_input.c).

#ifndef SOS_LUA_INPUT_H
#define SOS_LUA_INPUT_H

#include <stddef.h>

#include "lua.h"

// The longest prompt, in bytes: one short line in front of what is typed.
#define LUA_INPUT_PROMPT_MAX 80

// Pose `prompt` (NUL-terminated, at most LUA_INPUT_PROMPT_MAX bytes, no control characters) and
// wait for the answer:
//    1: a line, *line and *len (without its newline; may be empty);
//    0: the end of input (Ctrl-D on an empty line);
//   -1: no answer, and *why says why (nobody to ask, interrupted).
typedef int (*lua_input_ask_fn)(const char *prompt, const char **line, size_t *len,
                                const char **why);

// Push the function sos.input([prompt]) -> the line typed, as a string; nil at the end of input;
// nil and why when there was no answer. The prompt is a string or a number, "" by default: one
// over LUA_INPUT_PROMPT_MAX bytes is an argument error, and its control characters (a newline,
// an escape) are shown as '.', since the shell redraws the prompt in place around what is typed.
void lua_input_push(lua_State *L, lua_input_ask_fn ask);

#endif
