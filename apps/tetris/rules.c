// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See rules.h.

#include "rules.h"

#include <string.h>

// How each piece starts: its box's width, and its first two rows, the leftmost cell the highest bit.
static const struct { uint8_t size, rows[2]; } SHAPE[] = {
    [I] = { 4, { 0x0, 0xf } }, [O] = { 2, { 0x3, 0x3 } }, [T] = { 3, { 0x2, 0x7 } }, [S] = { 3, { 0x3, 0x6 } },
    [Z] = { 3, { 0x6, 0x3 } }, [J] = { 3, { 0x4, 0x7 } }, [L] = { 3, { 0x1, 0x7 } },
};

bool tetris_cell(piece_t p, int turn, int row, int col) {
    int n = SHAPE[p].size;
    if (row < 0 || col < 0 || row >= n || col >= n)
        return false;
    for (; turn; turn--) {              // where the cell was before the last turn
        int was = n - 1 - col;
        col = row;
        row = was;
    }
    return row < 2 && SHAPE[p].rows[row] >> (n - 1 - col) & 1;
}

static bool fits(const tetris_t *g, int turn, int row, int col) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            if (tetris_cell(g->piece, turn, r, c) &&
                (row + r < 0 || row + r >= WELL_ROWS || col + c < 0 || col + c >= WELL_COLS ||
                 g->well[row + r][col + c]))
                return false;
    return true;
}

static uint32_t draw(tetris_t *g, uint32_t below) {
    g->random ^= g->random << 13;
    g->random ^= g->random >> 17;
    g->random ^= g->random << 5;
    return g->random % below;
}

static void fill_bag(tetris_t *g) {
    piece_t *seven = g->bag + g->in_bag;
    for (int i = 0; i < 7; i++)
        seven[i] = (piece_t)(I + i);
    for (int i = 6; i > 0; i--) {
        int k = (int)draw(g, (uint32_t)i + 1);
        piece_t was = seven[i];
        seven[i] = seven[k];
        seven[k] = was;
    }
    g->in_bag += 7;
}

static void came_down(tetris_t *g) {
    g->fall_ms = 0;
    if (g->row > g->lowest) {
        g->lowest = g->row;
        g->lie_moves = 0;
        g->lie_ms = 0;
    }
}

static void bring_next(tetris_t *g) {
    g->piece = g->bag[0];
    memmove(g->bag, g->bag + 1, (size_t)--g->in_bag * sizeof g->bag[0]);
    if (g->in_bag < 7)
        fill_bag(g);
    g->turn = 0;
    g->row = 0;
    g->col = (WELL_COLS - SHAPE[g->piece].size) / 2;
    g->fall_ms = g->lie_ms = g->lie_moves = 0;
    g->lowest = 0;
    g->pieces++;
    if (!fits(g, 0, g->row, g->col))
        g->over = true;
    else if (fits(g, 0, g->row + 1, g->col))
        g->lowest = ++g->row;           // into sight at once
}

void tetris_start(tetris_t *g, uint32_t seed) {
    memset(g, 0, sizeof *g);
    g->random = seed ? seed : 1;
    g->level = 1;
    fill_bag(g);
    bring_next(g);
}

// The piece moved or turned: its time on the ground starts again, but not for ever.
static void moved(tetris_t *g) {
    if (g->lie_moves < LOCK_MOVES) {
        g->lie_moves++;
        g->lie_ms = 0;
    }
}

bool tetris_move(tetris_t *g, int cols) {
    if (g->over || !fits(g, g->turn, g->row, g->col + cols))
        return false;
    g->col += cols;
    moved(g);
    return true;
}

// Where a turn puts the box if it doesn't fit where it is, as columns to the right and rows UP. Turning back
// is the same with the signs changed.
typedef struct { int8_t right, up; } kick_t;
static const kick_t
    TO_RIGHT[5] = { { 0, 0 }, { -1, 0 }, { -1, 1 }, { 0, -2 }, { -1, -2 } },    // from or to the right side
    TO_LEFT[5]  = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, -2 }, { 1, -2 } },
    LONG_A[5]   = { { 0, 0 }, { -2, 0 }, { 1, 0 }, { -2, -1 }, { 1, 2 } },      // the long piece's
    LONG_B[5]   = { { 0, 0 }, { -1, 0 }, { 2, 0 }, { -1, 2 }, { 2, -1 } };

bool tetris_turn(tetris_t *g, int way) {
    if (g->over)
        return false;
    int from = g->turn, to = (from + way) & 3, sign = 1;
    const kick_t *kicks;
    if (g->piece == I) {
        int first = way > 0 ? from : to;        // the clockwise turn this is, or undoes
        kicks = first & 1 ? LONG_B : LONG_A;
        sign = (first < 2) == (way > 0) ? 1 : -1;
    } else {
        int side = to & 1 ? to : from;          // one of the two is a side: 1 right, 3 left
        kicks = side == 1 ? TO_RIGHT : TO_LEFT;
        sign = to & 1 ? 1 : -1;
    }
    for (int i = 0; i < 5; i++) {
        int row = g->row - sign * kicks[i].up, col = g->col + sign * kicks[i].right;
        if (fits(g, to, row, col)) {
            g->turn = to;
            g->row = row;
            g->col = col;
            moved(g);
            return true;
        }
        if (g->piece == O)
            break;
    }
    return false;
}

static void stay(tetris_t *g) {
    static const int WORTH[] = { 0, 100, 300, 500, 800 };
    bool seen = false;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            if (tetris_cell(g->piece, g->turn, r, c)) {
                g->well[g->row + r][g->col + c] = (uint8_t)g->piece;
                seen |= g->row + r >= WELL_HIDDEN;
            }
    if (!seen) {                        // all of it above the visible rows
        g->over = true;
        return;
    }
    int full = 0;
    for (int r = WELL_ROWS - 1; r >= 0; r--) {
        if (!memchr(g->well[r], NONE, WELL_COLS))
            full++;
        else if (full)
            memcpy(g->well[r + full], g->well[r], WELL_COLS);
    }
    memset(g->well, NONE, (size_t)full * WELL_COLS);
    g->score += WORTH[full] * g->level;
    g->lines += full;
    g->level = 1 + g->lines / 10;
    bring_next(g);
}

bool tetris_down(tetris_t *g) {
    if (g->over || !fits(g, g->turn, g->row + 1, g->col))
        return false;
    g->row++;
    g->score++;
    came_down(g);
    return true;
}

int tetris_bottom(const tetris_t *g) {
    int row = g->row;
    while (fits(g, g->turn, row + 1, g->col))
        row++;
    return row;
}

void tetris_drop(tetris_t *g) {
    if (g->over)
        return;
    int to = tetris_bottom(g);
    g->score += 2 * (to - g->row);
    g->row = to;
    stay(g);
}

// (0.8 - 0.007 (level - 1)) to the power of level - 1, in seconds.
int tetris_level_ms(int level) {
    static const uint16_t MS[] = { 1000, 793, 618, 473, 355, 262, 190, 135, 94, 64, 43, 28, 18, 11, 7 };
    int last = (int)(sizeof MS / sizeof MS[0]);
    return MS[(level < 1 ? 1 : level > last ? last : level) - 1];
}

int tetris_due(const tetris_t *g) {
    int left = fits(g, g->turn, g->row + 1, g->col) ? tetris_level_ms(g->level) - g->fall_ms
                                                    : LOCK_MS - g->lie_ms;
    return left < 1 ? 1 : left;
}

void tetris_pass(tetris_t *g, int ms) {
    while (ms > 0 && !g->over) {
        int step = tetris_due(g);
        bool falls = fits(g, g->turn, g->row + 1, g->col), now = step <= ms;
        if (!now)
            step = ms;
        ms -= step;
        if (falls) {
            g->fall_ms += step;
            if (now) {
                g->row++;
                came_down(g);
            }
        } else {
            g->lie_ms += step;
            if (now)
                stay(g);
        }
    }
}

piece_t tetris_next(const tetris_t *g) {
    return g->bag[0];
}
