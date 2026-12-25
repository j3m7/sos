// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See include/screen.h. Rows are packed as start/edit/taskscreen_abi.h says, and go out when they are shown or the
// buffer is full.

#include "screen.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "edit/taskscreen_abi.h"

static unsigned char draw[SOS_SCREEN_DATA];
static unsigned len = SOS_SCREEN_HEAD, row_at;          // row_at: where the row being written starts; 0: none
static int changed, cursor_row = -1, cursor_col, n_rows, n_cols;
static struct { uint16_t rows, cols; uint32_t key[16]; } got;
static int n_keys, next_key;
static int failed;                                      // the error of a part of this frame that went out before its end

static int ask(int number, uintptr_t a, unsigned b, unsigned c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    if (r0 >= 0)
        return r0;
    errno = -r0;
    return -1;
}

static void put16(unsigned char *to, unsigned v) {
    to[0] = (unsigned char)v;
    to[1] = (unsigned char)(v >> 8);
}

static void take_size(void) {
    n_rows = got.rows;
    n_cols = got.cols;
}

void screen_size(int *rows, int *cols) {
    if (rows)
        *rows = n_rows;
    if (cols)
        *cols = n_cols;
}

int screen_open(int *rows, int *cols) {
    if (ask(SOS_CALL_SCREEN_OPEN, (uintptr_t)&got, 4, 0) < 0)
        return -1;
    len = SOS_SCREEN_HEAD;
    row_at = 0;
    changed = n_keys = next_key = failed = 0;
    cursor_row = -1;
    take_size();
    screen_size(rows, cols);
    return 0;
}

static void end_row(void) {
    if (row_at)
        put16(draw + row_at + 2, len - row_at - SOS_SCREEN_ROW_HEAD);
    row_at = 0;
}

static int send(unsigned bytes, int whole) {
    draw[0] = (unsigned char)((whole ? SOS_SCREEN_DRAW_END : 0) | (cursor_row >= 0 ? SOS_SCREEN_DRAW_CURSOR : 0));
    put16(draw + 1, cursor_row >= 0 ? (unsigned)cursor_row : 0);
    put16(draw + 3, (unsigned)cursor_col);
    return ask(SOS_CALL_SCREEN_DRAW, (uintptr_t)draw, bytes, 0);
}

// Room for `more` bytes: the rows before this one go out if it has to be. 0: this row alone is too long.
static int room(unsigned more) {
    if (len + more <= sizeof draw)
        return 1;
    unsigned from = row_at ? row_at : len, own = len - from;
    if (from == SOS_SCREEN_HEAD)
        return 0;
    if (send(from, 0) < 0 && !failed)
        failed = errno;
    memmove(draw + SOS_SCREEN_HEAD, draw + from, own);
    len = SOS_SCREEN_HEAD + own;
    if (row_at)
        row_at = SOS_SCREEN_HEAD;
    return len + more <= sizeof draw;
}

void screen_row(int row) {
    end_row();
    if (row < 0 || row > 0xffff)
        return;
    room(SOS_SCREEN_ROW_HEAD);
    row_at = len;
    put16(draw + len, (unsigned)row);
    len += SOS_SCREEN_ROW_HEAD;
    changed = 1;
}

void screen_text(unsigned attributes, const char *text) {
    if (!row_at || !room(3))
        return;
    draw[len++] = SOS_SCREEN_ATTR;
    put16(draw + len, attributes);
    len += 2;
    for (; *text && room(1); text++)
        draw[len++] = (unsigned char)*text;
}

void screen_cursor(int row, int col) {
    cursor_row = row;
    cursor_col = col > 0 ? col : 0;
    changed = 1;
}

int screen_show(void) {
    end_row();
    if (!changed)
        return 0;
    int r = send(len, 1);
    len = SOS_SCREEN_HEAD;
    changed = 0;
    if (failed && r >= 0) {
        errno = failed;
        r = -1;
    }
    failed = 0;
    return r;
}

int screen_key(int ms) {
    if (screen_show() < 0)
        return -1;
    if (next_key == n_keys) {
        int n = ask(SOS_CALL_SCREEN_KEY, (uintptr_t)&got, sizeof got, ms < 0 ? SOS_SCREEN_FOREVER : (unsigned)ms);
        n_keys = next_key = 0;
        if (n < 0)
            return -1;
        take_size();
        if (!n)
            return SCREEN_NO_KEY;
        n_keys = n;
    }
    return (int)got.key[next_key++];
}

int screen_close(void) { return ask(SOS_CALL_SCREEN_CLOSE, 0, 0, 0); }
