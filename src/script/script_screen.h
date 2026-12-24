// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What crosses between the cores for a script's full screen (LR_SCREEN, script_bridge.h): core 1's
// side packs it (Lua's: lua/lua_screen.h), core 0's reads it (script_screen_view.h).

#ifndef SOS_SCRIPT_SCREEN_H
#define SOS_SCRIPT_SCREEN_H

#include <stdint.h>

// LR_SCREEN's offset: what is asked.
#define SCRIPT_SCREEN_OPEN  1      // -> data: u16 rows, u16 cols (little-endian)
#define SCRIPT_SCREEN_DRAW  2      // data/len: a draw (below)
#define SCRIPT_SCREEN_KEY   3      // arg: ms to wait (SCRIPT_SCREEN_FOREVER: no limit) -> result: keys,
                                // data: u16 rows, u16 cols, then a u32 per key
#define SCRIPT_SCREEN_CLOSE 4
#define SCRIPT_SCREEN_FOREVER UINT32_MAX

// The most bytes one request carries (SCRIPT_REQ_DATA).
#define SCRIPT_SCREEN_DATA 4096
// The most keys one SCRIPT_SCREEN_KEY answer carries.
#define SCRIPT_SCREEN_KEYS_MAX 64

// A draw: a header, then rows, each u16 row (from 0), u16 length, its bytes. A row's bytes are
// text, where 0x00 lo hi switches the attributes of what follows (SCRIPT_SCREEN_A_*, a u16). A
// row may come more than once: the last one counts.
#define SCRIPT_SCREEN_DRAW_END    0x01   // header flags: the frame is complete, show it
#define SCRIPT_SCREEN_DRAW_CURSOR 0x02   // ... and the cursor is shown, at the header's place
#define SCRIPT_SCREEN_HEAD 5             // u8 flags, u16 cursor row, u16 cursor column (from 0)
#define SCRIPT_SCREEN_ROW_HEAD 4
#define SCRIPT_SCREEN_ATTR 0x00          // the attribute switch's first byte

// Attributes: four flags, then the foreground and background colours (0: the terminal's own,
// 1 to 8: SGR colours 0 to 7).
#define SCRIPT_SCREEN_A_BOLD      0x0001
#define SCRIPT_SCREEN_A_DIM       0x0002
#define SCRIPT_SCREEN_A_UNDERLINE 0x0004
#define SCRIPT_SCREEN_A_REVERSE   0x0008
#define SCRIPT_SCREEN_A_FG_SHIFT  4
#define SCRIPT_SCREEN_A_BG_SHIFT  8

// Keys as core 0 queues them: a byte (0x00-0x7f) or a keys.h KEY_* code as itself; a character
// past ASCII as SCRIPT_SCREEN_CHAR + its code point; the terminal's new size as SCRIPT_SCREEN_RESIZE.
#define SCRIPT_SCREEN_CHAR   0x01000000u
#define SCRIPT_SCREEN_RESIZE 0x02000000u

#endif
