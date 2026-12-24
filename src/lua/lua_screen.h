// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.screen: a script draws a full screen by rows and reads keys, for menus and forms written in
// Lua (sos-apps' widgets). The screen is core 0's: the script's job becomes a view of the
// full-screen host (edit/fshost.h) while it is open, which keeps the rows the script sent, draws
// the ones that changed (edit/screen.h) and queues the keys typed (script_screen_view.h). This is the
// Lua side, on core 1: the screen object, its rows packed into requests to core 0, and the keys'
// names. Pure Lua C API, so it's tested on the host with a fake core 0 (tests/test_lua_screen.c).
//
//   s = sos.screen.open()        -> the screen, or nil and why (one at a time; only a script in
//                                   a shell's foreground, not in a pipe or the background)
//   s:size()                     -> rows, cols
//   s:row(r, spans)              row r (from 1) shows spans: a string, or a list whose items are
//                                strings or {text, attrs}; attrs is words from bold dim
//                                underline reverse, a colour (black red green yellow blue
//                                magenta cyan white) and on_<colour> for the background
//   s:cursor(r, c) / s:cursor()  where the cursor is shown (from 1), or hidden
//   s:flush()                    -> true, or nil and why: the rows set since the last flush go out
//   s:key([timeout])             -> a key's name; nil after `timeout` seconds (none: no limit);
//                                   nil and why when it can't (interrupted). Flushes first.
//   s:close()                    the shell's screen again (also when closed as a to-be-closed
//                                variable, and when the script ends; collected while open, at
//                                the next open)
//
// Keys: a character as itself ("a", "é"), "enter" (also C-j, C-m), "tab" (C-i), "backspace"
// (C-h), "esc", the other "C-a" to "C-z" but C-c (it stops the script, as anywhere else) and C-l
// (it draws the screen again and asks the terminal's size), "up" "down" "left" "right" "home"
// "end" "insert" "delete" "pgup" "pgdn", "C-left" "C-right" "C-home" "C-end", "S-" before an
// arrow, home, end or page key (and "S-C-" before the Ctrl ones), "M-d" and "M-backspace", and
// "resize" when the terminal's size changed (s:size() has the new one). Keys SOS doesn't name
// (function keys) aren't given.

#ifndef SOS_LUA_SCREEN_H
#define SOS_LUA_SCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lua.h"
#include "script/script_screen.h"

// Core 0, as core 1 asks it (lua_core1.c; a fake in the tests). Each returns 0 or more, or -1
// with *why set.
typedef struct {
    int (*open)(int *rows, int *cols, const char **why);
    int (*draw)(const uint8_t *data, size_t len, const char **why);
    // Up to SCRIPT_SCREEN_KEYS_MAX keys into keys, waiting up to ms for the first; the size now.
    int (*key)(uint32_t ms, uint32_t *keys, int *rows, int *cols, const char **why);
    void (*close)(void);
} lua_screen_ops_t;

// Push the table sos.screen (with open()) for these ops, which must outlive the state.
void lua_screen_push(lua_State *L, const lua_screen_ops_t *ops);

// The name of key `k` as s:key() gives it, into out (at least 16 bytes); false for a key a
// script doesn't get (an unknown code).
bool lua_screen_key_name(uint32_t k, char *out);

#endif
