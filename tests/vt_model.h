// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small terminal model for testing the line renderer (src/shell/lineedit.c): it applies what
// the renderer sends the way xterm does, independently of the renderer's own layout code, so a
// test can check that the screen shows the prompt and the line and that the cursor is where it
// should be. Written from the terminal's side:
//   - text: UTF-8 characters, widths from charwidth(); a zero-width character joins the cell
//     before it; a character that doesn't fit in what's left of the row goes to the next row
//     (a wide character at the last column leaves it empty); writing the last column leaves
//     the cursor there in the "pending wrap" state, and the next character wraps first;
//     writing over half of a wide character blanks its other half;
//   - CR, LF, BS (one column left, not across rows); CSI n A/B/C/D (cursor up/down/right/left,
//     clamped, cancelling a pending wrap);
//     CSI J (erase from the cursor to the end of the screen), CSI K (to the end of the row);
//     for Ctrl-L (docs/design/line-editing-2.md §2): CSI row;col H (clamped), CSI 2 J (erase
//     the whole screen), ESC 7 / ESC 8 (save and restore the cursor), CSI 6 n (a question to
//     the terminal: no change on screen).
// No scrolling: tests stay within VT_ROWS rows. Header-only, host tests and fuzz targets.

#ifndef SOS_VT_MODEL_H
#define SOS_VT_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "shell/charwidth.h"

#ifndef VT_ROWS                     // a user may make the model smaller (fuzz targets)
#define VT_ROWS 160
#endif
#ifndef VT_COLS
#define VT_COLS 200
#endif
#ifndef VT_CELL
#define VT_CELL 96                  // a character and the zero-width ones joined to it
#endif

typedef struct {
    char cell[VT_ROWS][VT_COLS][VT_CELL];   // "" empty; "\x01" the right half of a wide char
    unsigned width, row, col;
    bool pending;
    unsigned saved_row, saved_col;  // ESC 7
    bool broken;                    // ran off the model (rows, a cell's size): don't trust it
    unsigned char esc[16];
    size_t esc_len;
    unsigned char utf[4];
    size_t utf_len, utf_want;
} vt_t;

static inline void vt_init(vt_t *vt, unsigned width) {
    memset(vt, 0, sizeof(*vt));
    vt->width = width < VT_COLS ? width : VT_COLS;
}

static inline void vt_clear_from(vt_t *vt, unsigned row, unsigned col) {
    for (unsigned r = row; r < VT_ROWS; r++)
        for (unsigned c = r == row ? col : 0; c < VT_COLS; c++)
            vt->cell[r][c][0] = '\0';
}

static inline void vt_join(vt_t *vt, unsigned r, unsigned c, const unsigned char *b, size_t n) {
    if (vt->cell[r][c][0] == '\x01' && c > 0)
        c--;                                    // the right half: the character is to the left
    size_t have = strlen(vt->cell[r][c]);
    if (have + n >= VT_CELL) {
        vt->broken = true;
        return;
    }
    memcpy(vt->cell[r][c] + have, b, n);
    vt->cell[r][c][have + n] = '\0';
}

static inline void vt_char(vt_t *vt, const unsigned char *b, size_t n, uint32_t cp) {
    int w = charwidth(cp);
    if (w <= 0) {                               // joins the character before the cursor
        if (vt->pending)
            vt_join(vt, vt->row, vt->col, b, n);
        else if (vt->col > 0)
            vt_join(vt, vt->row, vt->col - 1, b, n);
        return;
    }
    if (vt->pending) {
        vt->row++;
        vt->col = 0;
        vt->pending = false;
    }
    if (vt->col + (unsigned)w > vt->width) {
        vt->row++;
        vt->col = 0;
    }
    if (vt->row >= VT_ROWS || n >= VT_CELL) {
        vt->broken = true;
        return;
    }
    // Writing over half of a wide character blanks its other half, as xterm does.
    for (unsigned c = vt->col; c < vt->col + (unsigned)w && c < VT_COLS; c++) {
        char *cell = vt->cell[vt->row][c];
        if (cell[0] == '\x01' && c > 0)
            vt->cell[vt->row][c - 1][0] = '\0';      // a right half: its left half goes
        else if (cell[0] && c + 1 < VT_COLS && vt->cell[vt->row][c + 1][0] == '\x01')
            vt->cell[vt->row][c + 1][0] = '\0';      // a left half: its right half goes
        cell[0] = '\0';
    }
    memcpy(vt->cell[vt->row][vt->col], b, n);
    vt->cell[vt->row][vt->col][n] = '\0';
    if (w == 2 && vt->col + 1 < VT_COLS)
        strcpy(vt->cell[vt->row][vt->col + 1], "\x01");
    vt->col += (unsigned)w;
    if (vt->col >= vt->width) {
        vt->col = vt->width - 1;
        vt->pending = true;
    }
}

static inline void vt_csi(vt_t *vt) {
    unsigned p[2] = {0, 0}, np = 0;
    for (size_t i = 2; i + 1 < vt->esc_len; i++) {
        if (vt->esc[i] == ';')
            np = 1;
        else
            p[np] = p[np] * 10 + (unsigned)(vt->esc[i] - '0');
    }
    unsigned n = p[0];
    char final = (char)vt->esc[vt->esc_len - 1];
    vt->pending = false;
    switch (final) {
    case 'H':                                   // 1-based, 0 or none meaning 1, clamped
        vt->row = (p[0] ? p[0] - 1 : 0) < VT_ROWS ? (p[0] ? p[0] - 1 : 0) : VT_ROWS - 1;
        vt->col = (p[1] ? p[1] - 1 : 0) < vt->width ? (p[1] ? p[1] - 1 : 0) : vt->width - 1;
        break;
    case 'n': break;                            // ESC [ 6 n: the terminal answers, nothing shown
    case 'A': vt->row = n > vt->row ? 0 : vt->row - n; break;
    case 'B': vt->row += n; if (vt->row >= VT_ROWS) vt->broken = true; break;
    case 'C': vt->col = vt->col + n >= vt->width ? vt->width - 1 : vt->col + n; break;
    case 'D': vt->col = n > vt->col ? 0 : vt->col - n; break;
    case 'J': n == 2 ? vt_clear_from(vt, 0, 0) : vt_clear_from(vt, vt->row, vt->col); break;
    case 'K':                                   // erase from the cursor to the end of the row
        for (unsigned c = vt->col; c < VT_COLS; c++)
            vt->cell[vt->row][c][0] = '\0';
        break;
    default:  vt->broken = true; break;         // the renderer sends nothing else
    }
}

static inline void vt_feed(vt_t *vt, const char *s, size_t n) {
    for (size_t i = 0; i < n && !vt->broken; i++) {
        unsigned char c = (unsigned char)s[i];
        if (vt->esc_len) {
            vt->esc[vt->esc_len++] = c;
            if (vt->esc_len == 2 && (c == '7' || c == '8')) {     // save / restore the cursor
                if (c == '7') {
                    vt->saved_row = vt->row;
                    vt->saved_col = vt->col;
                } else {
                    vt->row = vt->saved_row;
                    vt->col = vt->saved_col;
                }
                vt->pending = false;
                vt->esc_len = 0;
            } else if (vt->esc_len == 2 && c != '[')
                vt->broken = true;
            else if (vt->esc_len > 2 && c >= 0x40 && c <= 0x7e) {
                vt_csi(vt);
                vt->esc_len = 0;
            } else if (vt->esc_len >= sizeof(vt->esc))
                vt->broken = true;
            continue;
        }
        if (c == 0x1b) {
            vt->esc[vt->esc_len++] = c;
        } else if (c == '\r') {
            vt->col = 0;
            vt->pending = false;
        } else if (c == '\b') {
            if (vt->col > 0 && !vt->pending)
                vt->col--;
            vt->pending = false;
        } else if (c == '\n') {
            vt->row++;
            vt->pending = false;
            if (vt->row >= VT_ROWS)
                vt->broken = true;
        } else if (vt->utf_len) {
            vt->utf[vt->utf_len++] = c;
            if (vt->utf_len == vt->utf_want) {
                uint32_t cp = vt->utf[0] & (0x7f >> vt->utf_want);
                for (size_t k = 1; k < vt->utf_want; k++)
                    cp = cp << 6 | (vt->utf[k] & 0x3f);
                vt_char(vt, vt->utf, vt->utf_len, cp);
                vt->utf_len = 0;
            }
        } else if (c >= 0x80) {
            vt->utf_want = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
            vt->utf[0] = c;
            vt->utf_len = 1;
        } else if (c >= 0x20) {
            vt_char(vt, &c, 1, c);
        } else {
            vt->broken = true;                  // no other control byte expected
        }
    }
}

// What the screen shows, row after row, empty cells and right halves left out.
static inline size_t vt_text(const vt_t *vt, char *out, size_t cap) {
    size_t n = 0;
    for (unsigned r = 0; r < VT_ROWS; r++)
        for (unsigned c = 0; c < vt->width; c++) {
            const char *cell = vt->cell[r][c];
            if (!cell[0] || cell[0] == '\x01')
                continue;
            size_t k = strlen(cell);
            if (n + k >= cap)
                return n;
            memcpy(out + n, cell, k);
            n += k;
        }
    out[n] = '\0';
    return n;
}

// Do two screens look the same to a person? Cell by cell, a space and an empty cell alike
// ("\b \b" leaves spaces where text was).
static inline bool vt_same_screen(const vt_t *a, const vt_t *b) {
    for (unsigned r = 0; r < VT_ROWS; r++)
        for (unsigned c = 0; c < VT_COLS; c++) {
            const char *x = a->cell[r][c], *y = b->cell[r][c];
            bool bx = !x[0] || (x[0] == ' ' && !x[1]), by = !y[0] || (y[0] == ' ' && !y[1]);
            if (bx != by || (!bx && strcmp(x, y) != 0))
                return false;
        }
    return true;
}

// The cursor, a pending wrap counted as the next row's column 0 (where the next character goes).
static inline void vt_cursor(const vt_t *vt, unsigned *row, unsigned *col) {
    *row = vt->pending ? vt->row + 1 : vt->row;
    *col = vt->pending ? 0 : vt->col;
}

#endif
