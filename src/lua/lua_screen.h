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

// --- what crosses to core 0 (LR_SCREEN, script_bridge.h) -------------------------------------------

// LR_SCREEN's offset: what is asked.
#define LUA_SCREEN_OPEN  1      // -> data: u16 rows, u16 cols (little-endian)
#define LUA_SCREEN_DRAW  2      // data/len: a draw (below)
#define LUA_SCREEN_KEY   3      // arg: ms to wait (LUA_SCREEN_FOREVER: no limit) -> result: keys,
                                // data: u16 rows, u16 cols, then a u32 per key
#define LUA_SCREEN_CLOSE 4
#define LUA_SCREEN_FOREVER UINT32_MAX

// The most bytes one request carries (SCRIPT_REQ_DATA).
#define LUA_SCREEN_DATA 4096
// The most keys one LUA_SCREEN_KEY answer carries.
#define LUA_SCREEN_KEYS_MAX 64

// A draw: a header, then rows, each u16 row (from 0), u16 length, its bytes. A row's bytes are
// text, where 0x00 lo hi switches the attributes of what follows (LUA_SCREEN_A_*, a u16). A
// row may come more than once: the last one counts.
#define LUA_SCREEN_DRAW_END    0x01   // header flags: the frame is complete, show it
#define LUA_SCREEN_DRAW_CURSOR 0x02   // ... and the cursor is shown, at the header's place
#define LUA_SCREEN_HEAD 5             // u8 flags, u16 cursor row, u16 cursor column (from 0)
#define LUA_SCREEN_ROW_HEAD 4
#define LUA_SCREEN_ATTR 0x00          // the attribute switch's first byte

// Attributes: four flags, then the foreground and background colours (0: the terminal's own,
// 1 to 8: SGR colours 0 to 7).
#define LUA_SCREEN_A_BOLD      0x0001
#define LUA_SCREEN_A_DIM       0x0002
#define LUA_SCREEN_A_UNDERLINE 0x0004
#define LUA_SCREEN_A_REVERSE   0x0008
#define LUA_SCREEN_A_FG_SHIFT  4
#define LUA_SCREEN_A_BG_SHIFT  8

// Keys as core 0 queues them: a byte (0x00-0x7f) or a keys.h KEY_* code as itself; a character
// past ASCII as LUA_SCREEN_CHAR + its code point; the terminal's new size as LUA_SCREEN_RESIZE.
#define LUA_SCREEN_CHAR   0x01000000u
#define LUA_SCREEN_RESIZE 0x02000000u

// --- the Lua side --------------------------------------------------------------------------------

// Core 0, as core 1 asks it (lua_core1.c; a fake in the tests). Each returns 0 or more, or -1
// with *why set.
typedef struct {
    int (*open)(int *rows, int *cols, const char **why);
    int (*draw)(const uint8_t *data, size_t len, const char **why);
    // Up to LUA_SCREEN_KEYS_MAX keys into keys, waiting up to ms for the first; the size now.
    int (*key)(uint32_t ms, uint32_t *keys, int *rows, int *cols, const char **why);
    void (*close)(void);
} lua_screen_ops_t;

// Push the table sos.screen (with open()) for these ops, which must outlive the state.
void lua_screen_push(lua_State *L, const lua_screen_ops_t *ops);

// The name of key `k` as s:key() gives it, into out (at least 16 bytes); false for a key a
// script doesn't get (an unknown code).
bool lua_screen_key_name(uint32_t k, char *out);

#endif
