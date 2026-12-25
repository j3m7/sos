// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The rules of Tetris without a screen, keys or a clock: the well, the falling piece, and what a move, a turn
// or the passing of time does to them. The same seed and the same calls always give the same game, which is
// what check.c rests on.

#ifndef TETRIS_RULES_H
#define TETRIS_RULES_H

#include <stdbool.h>
#include <stdint.h>

#define WELL_COLS   10
#define WELL_HIDDEN 2                   // rows above the visible ones, where a piece starts
#define WELL_ROWS   (WELL_HIDDEN + 20)
#define LOCK_MS     500                 // how long a piece lies before it stays
#define LOCK_MOVES  15                  // ... and how often a move may start that time again

typedef enum { NONE, I, O, T, S, Z, J, L } piece_t;     // also what a cell of the well holds

typedef struct {
    uint8_t well[WELL_ROWS][WELL_COLS]; // row 0 is the top
    piece_t piece;                      // the falling one, in its box of 4 x 4
    int turn;                           // 0 to 3, clockwise from how it starts
    int row, col;                       // of its box's corner; may lie outside the well
    piece_t bag[14];                    // the pieces to come: one or two of the seven, shuffled
    int in_bag;
    uint32_t random;
    int fall_ms;                        // since it last fell
    int lie_ms, lie_moves, lowest;      // since it came to lie; moves used up; the lowest row it reached
    int score, lines, level, pieces;
    bool over;
} tetris_t;

void tetris_start(tetris_t *g, uint32_t seed);
// Whether it could. A turn tries the five places the usual rules (SRS) allow; `way` is 1, or -1 for left.
bool tetris_move(tetris_t *g, int cols);
bool tetris_turn(tetris_t *g, int way);
bool tetris_down(tetris_t *g);          // one row, for a point
void tetris_drop(tetris_t *g);          // to the bottom, two points a row, and it stays
void tetris_pass(tetris_t *g, int ms);  // time passes: the piece falls, or stays where it lies
int tetris_due(const tetris_t *g);      // ms until tetris_pass() would change something, at least 1
piece_t tetris_next(const tetris_t *g);
int tetris_bottom(const tetris_t *g);   // the row its box would have after a drop
bool tetris_cell(piece_t p, int turn, int row, int col);        // whether the piece fills that cell of its box
int tetris_level_ms(int level);         // how long a row takes

#endif
