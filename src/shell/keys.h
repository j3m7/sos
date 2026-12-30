// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_KEYS_H
#define SOS_KEYS_H

#include <stdbool.h>
#include <stdint.h>

// Terminal key decoding. Terminals send special keys as escape sequences: CSI "ESC [ params
// final" (arrows, Home/End, Delete, PgUp/PgDn, the cursor position report), SS3 "ESC O x"
// (application-mode arrows, F1-F4) and "ESC x" (Alt+key). A terminal's answers can also be strings,
// "ESC ] text", "ESC P text", "ESC ^ text" or "ESC _ text" up to "ESC \\" or BEL: dropped whole. keys_feed() takes one input byte at a
// time, so a sequence may be split across reads, and turns each complete sequence into one key
// code. Pure C, host tested.

typedef struct {
    unsigned char state;        // where in a sequence we are (keys.c)
    unsigned char nparams;      // CSI parameters seen so far (separated by ';')
    bool priv;                  // CSI with a private marker ('<', '=', '>', '?') or an
                                // intermediate byte (0x20-0x2f): never a key
    unsigned char skip;         // after ESC: UTF-8 continuation bytes of an Alt+character left
    unsigned short param[2];    // the first two CSI parameters, capped at 9999
    unsigned short len;         // bytes of a string so far
    uint32_t now_ms;            // keys_time()'s
    uint32_t since_ms;          // and when the string began
} keys_t;

#define KEYS_INIT { 0 }

// Inside a sequence or a string: its next bytes belong to it, whatever they are.
static inline bool keys_midway(const keys_t *k) {
    return k->state != 0;
}

// keys_feed() results: a plain byte (0x00-0xff) is returned as itself; a special key as one of
// these. KEYS_NONE: the byte was part of a sequence, nothing to act on (yet).
enum {
    KEYS_NONE = -1,
    KEY_UP = 0x100,
    KEY_DOWN,
    KEY_RIGHT,
    KEY_LEFT,
    KEY_HOME,
    KEY_END,
    KEY_INSERT,
    KEY_DELETE,
    KEY_PGUP,
    KEY_PGDN,
    // A word left or right: Ctrl+Left/Right or Alt+Left/Right (xterm "ESC [ 1 ; 5 D" and
    // "; 3", rxvt "ESC O d"), or Alt+B/Alt+F, which is what macOS terminals send for Option+arrow.
    KEY_WORD_LEFT,
    KEY_WORD_RIGHT,
    // Alt+D (ESC d) and Alt+Backspace (ESC DEL, or ESC Ctrl-H): delete the word after or before
    // the cursor (the shell's line editing, docs/design/line-editing.md).
    KEY_WORD_DELETE,
    KEY_WORD_BACKSPACE,
    KEY_CTRL_HOME,              // Ctrl+Home/End: xterm "ESC [ 1 ; 5 H", "ESC [ 1 ; 5 ~", rxvt "ESC [ 7 ^"
    KEY_CTRL_END,
    // Answer to "ESC [ 6 n" (where is the cursor?): "ESC [ row ; col R". keys_t.param[0] is the
    // row and param[1] the column, both from 1. The same bytes are Ctrl/Shift+F3 on some
    // terminals ("ESC [ 1 ; 5 R"), so treat it as an answer only after asking.
    KEY_CURSOR_POS,
    // Never decoded from input: the shell gives it to a full-screen program (shell_raw_key) when
    // its channel was replaced, an SSH shell attached again (ssh/detach.h). The program redraws
    // for the new terminal (fsterm_attached).
    KEY_ATTACHED,
    // Never decoded from input: to a job that takes what is typed as bytes (shell_run_bytes), just
    // before the console is locked. The job puts the terminal back and draws nothing until
    // KEY_ATTACHED (shell/console_hold.c).
    KEY_LOCKED,
    // Never decoded from input either: an SSH client's window changed size (a window-change
    // request, ssh/sshd.c). The program asks the terminal its size again (fsterm_resized), as
    // for Ctrl-L. The console has no such signal.
    KEY_RESIZED,
    // Shift + a movement key (xterm "ESC [ 1 ; 2 A" and the like, the modifier with Shift in it;
    // rxvt "ESC [ a".."d"): the editor extends a selection with them (#748). Everything else
    // takes them as the key without Shift (keys_unshift()). Shift+Ctrl+Left/Right is
    // KEY_SHIFT_WORD_*, Shift+Ctrl+Home/End KEY_SHIFT_CTRL_*.
    KEY_SHIFT_UP,
    KEY_SHIFT_DOWN,
    KEY_SHIFT_RIGHT,
    KEY_SHIFT_LEFT,
    KEY_SHIFT_HOME,
    KEY_SHIFT_END,
    KEY_SHIFT_PGUP,
    KEY_SHIFT_PGDN,
    KEY_SHIFT_WORD_LEFT,
    KEY_SHIFT_WORD_RIGHT,
    KEY_SHIFT_CTRL_HOME,
    KEY_SHIFT_CTRL_END,
    KEYS_PAST_LAST,             // no key: one more than the last (tests/test_lua_screen.c goes through them)
};

// A KEY_SHIFT_* key as the key without Shift (KEY_SHIFT_UP -> KEY_UP); any other key as itself.
// For everything but the editor's selection: the shell's line editor and the pager (Shift+Up
// recalls history as Up does).
int keys_unshift(int key);

// A string is dropped to its end, but never for longer than this: what follows counts as typed.
#define KEYS_STRING_MAX 4096
#define KEYS_STRING_MS 1000
// Alt+] and the like begin as a string does. It is one only if a character that terminals begin an
// answer with follows, and this soon; otherwise the next key counts, as after any Alt+key. Keys that
// waited while a job ran have no pause between them: Alt+] and then 'l', 'L', 'I' or a digit among
// those is taken for a string.
#define KEYS_STRING_START_MS 100

// The time, in ms from any start (it may wrap): before each byte. Without it only the
// limit in bytes holds.
void keys_time(keys_t *k, uint32_t now_ms);

// Decode one byte. A control character (below 0x20) in the middle of a sequence abandons the
// sequence and is returned as itself, so a stray ESC can't swallow Enter or Ctrl-C; in a string only
// Ctrl-C does. Unknown
// sequences give KEYS_NONE. A modifier on a known key is ignored, except the ones that make
// KEY_WORD_*, KEY_CTRL_HOME/END and KEY_SHIFT_* (Shift: keys_unshift() turns those back). Alt+key is dropped whole, a UTF-8 character
// included, except Alt+B, Alt+F, Alt+D and Alt+Backspace (KEY_WORD_*). A lone Esc can't be told from the start of a
// sequence, so it swallows the next key: full-screen programs shouldn't rely on Esc.
int keys_feed(keys_t *k, unsigned char c);

#endif
