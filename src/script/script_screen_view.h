// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.screen on core 0 (edit/taskscreen_abi.h): what the script's screen shows and the keys waiting for
// it, without the shell. A draw from core 1 is applied to the rows kept here; the frame driver
// (edit/screen.h) asks for each row rendered, its attributes as SGR switches, laid out like any
// text on the screen (a control or an escape shows as '?', so a script can't move the cursor or
// change the terminal). Keys are queued as the script reads them: a character past ASCII whole,
// a new size as SOS_KEY_RESIZE. Pure C, host tested with the Lua side
// (tests/test_lua_screen.c); the view around it is edit/taskscreen.c's.

#ifndef SOS_SCRIPT_SCREEN_VIEW_H
#define SOS_SCRIPT_SCREEN_VIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/screen.h"

#define LSV_KEYS 256                // keys waiting at most; more are dropped (lsv_t.lost)
#define LSV_KEYS_FULL (LSV_KEYS - 8)    // lsv_full(): room is left for a new size and a Ctrl-C

typedef struct {
    char *text;                     // the row's bytes as the script sent them (heap, HEAP_EDIT)
    uint16_t len, cap;
} lsv_row_t;

typedef struct {
    lsv_row_t row[SCREEN_ROWS_MAX];
    int crow, ccol;                 // the cursor (from 0), and whether it is shown
    bool cshown;
    uint32_t keys[LSV_KEYS];        // a ring
    unsigned khead, ktail;
    uint32_t lost;                  // how many were dropped
    uint32_t cp;                    // a UTF-8 character under way: its bits so far
    int need;                       // ... and the continuation bytes still to come
} lsv_t;

// Apply a draw (edit/taskscreen_abi.h's format) for a screen rows x cols. A row past the screen is
// ignored, and a row keeps only what a row of cols columns can show (LSV_ROW_MAX()), so what
// the script sends can't take more of core 0's memory than the screen shows. 0, or SOS_EINVAL if it is
// malformed, SOS_ENOMEM if a row's memory wasn't there (above the heap's reserve): the rows before it are
// applied, but none with unknown flags. *end: the frame is complete.
#define LSV_ROW_MAX(cols) ((size_t)(cols) * (SCREEN_UNIT_MAX + 3))
int lsv_draw(lsv_t *v, const uint8_t *data, size_t len, int rows, int cols, bool *end);
// Row r rendered for a screen `cols` wide into out (SCREEN_ROW_BYTES_FOR(cols) bytes).
size_t lsv_render(const lsv_t *v, int r, int cols, char *out);
// A key from the shell (keys.h), queued as the script reads it; KEY_* codes the host has taken
// (the size answer, a new terminal) never come here.
void lsv_key(lsv_t *v, int key);
// The code a task gets for a KEY_* one (SOS_KEY_*); 0: none, it is never sent.
uint32_t lsv_key_code(int key);
// The terminal's size changed: the script is told with a key.
void lsv_resized(lsv_t *v);
// Up to max keys from the queue into out; how many.
int lsv_take(lsv_t *v, uint32_t *out, int max);
bool lsv_has_keys(const lsv_t *v);
unsigned lsv_waiting(const lsv_t *v);
// The next keys had better wait where they are.
bool lsv_full(const lsv_t *v);
bool lsv_has_key(const lsv_t *v, uint32_t k);
// Every row's memory back to the heap.
void lsv_free(lsv_t *v);

#endif
