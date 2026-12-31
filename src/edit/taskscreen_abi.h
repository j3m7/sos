// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full screen (taskscreen.h) as a task on core 1 asks for it: the calls' numbers, what a draw looks like, and
// the keys. They are a promise to native programs (native/abi.h), which outlive a firmware update: a number is
// never used again for something else, and the format only grows. Scripts use the same. No SOS header is needed,
// since the programs' own library has a copy of this file.

#ifndef SOS_TASKSCREEN_ABI_H
#define SOS_TASKSCREEN_ABI_H

#include <stdint.h>

enum {
    SOS_CALL_SCREEN_OPEN = 37,          // to, bytes: the size, two uint16_t: rows, columns
    SOS_CALL_SCREEN_DRAW = 38,          // from, bytes: a draw (below)
    // to, bytes, how many ms at most: how many keys, 0 when the time is over. At `to` the size as from OPEN,
    // then a uint32_t a key, as many as there is room for. The others wait for the next call.
    SOS_CALL_SCREEN_KEY = 39,
    SOS_CALL_SCREEN_CLOSE = 40,
};

#define SOS_SCREEN_FOREVER  UINT32_MAX  // ms: until a key comes
#define SOS_SCREEN_DATA     4096u       // the most bytes of one draw: more goes in several
#define SOS_SCREEN_KEYS_MAX 64          // the most keys of one answer

// A draw: a header, then rows, each u16 row (from 0), u16 length, its bytes (all little-endian). A row's bytes are
// text, where 0x00 lo hi switches the attributes of what follows (SOS_SCREEN_A_*, a u16). A row may come more than
// once: the last one counts. A row past the bottom is ignored, and one too long is cut at the right edge.
#define SOS_SCREEN_DRAW_END    0x01     // header flags: the frame is complete, show it
#define SOS_SCREEN_DRAW_CURSOR 0x02     // ... and the cursor is shown, at the header's place
#define SOS_SCREEN_DRAW_KNOWN  0x03     // any other is refused, before a row is looked at
#define SOS_SCREEN_HEAD     5           // u8 flags, u16 cursor row, u16 cursor column (from 0)
#define SOS_SCREEN_ROW_HEAD 4
#define SOS_SCREEN_ATTR     0x00        // the attribute switch's first byte

// Attributes: four flags, then the foreground and background colours (0: the terminal's own, 1 to 8: SGR colours
// 0 to 7). Other colours and bits show as if they weren't set.
#define SOS_SCREEN_A_BOLD      0x0001
#define SOS_SCREEN_A_DIM       0x0002
#define SOS_SCREEN_A_UNDERLINE 0x0004
#define SOS_SCREEN_A_REVERSE   0x0008
#define SOS_SCREEN_A_FG_SHIFT  4
#define SOS_SCREEN_A_BG_SHIFT  8

// Keys: a byte 0x00 to 0x7f as itself (Enter is 0x0d, Tab 0x09, Backspace 0x7f or 0x08, Ctrl-A 0x01), a character past
// ASCII as SOS_KEY_CHAR + its code point, the terminal's new size as SOS_KEY_RESIZE, and these. A code that isn't
// known is to be skipped: later firmware may have more. Ctrl-L never comes.
// Ctrl-C (0x03) is a program's to answer: end, or stop what is under way. One that isn't taken for 5 s, without the time
// SOS works on the program's calls, ends the program, and Ctrl-\ ends it at once and
// never comes. In a script Ctrl-C ends the script and never comes, and Ctrl-\ is a key.
enum {
    SOS_KEY_UP = 0x100,
    SOS_KEY_DOWN = 0x101,
    SOS_KEY_RIGHT = 0x102,
    SOS_KEY_LEFT = 0x103,
    SOS_KEY_HOME = 0x104,
    SOS_KEY_END = 0x105,
    SOS_KEY_INSERT = 0x106,
    SOS_KEY_DELETE = 0x107,
    SOS_KEY_PGUP = 0x108,
    SOS_KEY_PGDN = 0x109,
    SOS_KEY_CTRL_LEFT = 0x10a,          // or Alt with the arrow, or Alt-B
    SOS_KEY_CTRL_RIGHT = 0x10b,
    SOS_KEY_ALT_D = 0x10c,
    SOS_KEY_ALT_BACKSPACE = 0x10d,
    SOS_KEY_CTRL_HOME = 0x10e,
    SOS_KEY_CTRL_END = 0x10f,
    SOS_KEY_SHIFT_UP = 0x110,
    SOS_KEY_SHIFT_DOWN = 0x111,
    SOS_KEY_SHIFT_RIGHT = 0x112,
    SOS_KEY_SHIFT_LEFT = 0x113,
    SOS_KEY_SHIFT_HOME = 0x114,
    SOS_KEY_SHIFT_END = 0x115,
    SOS_KEY_SHIFT_PGUP = 0x116,
    SOS_KEY_SHIFT_PGDN = 0x117,
    SOS_KEY_SHIFT_CTRL_LEFT = 0x118,
    SOS_KEY_SHIFT_CTRL_RIGHT = 0x119,
    SOS_KEY_SHIFT_CTRL_HOME = 0x11a,
    SOS_KEY_SHIFT_CTRL_END = 0x11b,
    SOS_KEY_CHAR = 0x01000000,
    SOS_KEY_RESIZE = 0x02000000,
};

#endif
