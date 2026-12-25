// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// check [pieces]: the rules (rules.c) without a person. First cases with a known answer; then a player that
// tries every place for each piece (400 of them, over several games) and prints what came of it, so that two
// compilers can be compared: apps/tetris/tests/test.sh. Ends with 1 if a case failed. The time goes to standard
// error, since it differs.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "rules.h"

static int failed;

static void is(const char *what, long got, long want) {
    if (got != want) {
        printf("FAILED %s: %ld, not %ld\n", what, got, want);
        failed = 1;
    }
}

// A game whose falling piece is `p`, in an empty well.
static void with(tetris_t *g, piece_t p, int row, int col) {
    tetris_start(g, 1);
    g->piece = p;
    g->turn = 0;
    g->row = row;
    g->col = col;
    g->lowest = row;
}

static void fill(tetris_t *g, int row, const char *cells) {
    for (int c = 0; c < WELL_COLS; c++)
        g->well[row][c] = cells[c] == '#' ? J : NONE;
}

static long place(const tetris_t *g) {
    return g->turn * 10000 + g->row * 100 + g->col;
}

static void shapes(void) {
    for (piece_t p = I; p <= L; p++)
        for (int turn = 0; turn < 4; turn++) {
            int cells = 0;
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    bool on = tetris_cell(p, turn, r, c);
                    cells += on;
                    putchar(on ? '#' : '.');
                }
                putchar(r < 3 ? ' ' : '\n');
            }
            is("cells", cells, 4);
        }
}

static void turns(void) {
    tetris_t g;
    for (piece_t p = I; p <= L; p++)
        for (int way = -1; way <= 1; way += 2) {
            with(&g, p, 8, 3);
            for (int i = 0; i < 4; i++)
                is("a turn in the open", tetris_turn(&g, way), true);
            is("four turns", place(&g), 803);
        }
    with(&g, T, 8, 0);                  // upright at the left wall, its box one column outside
    tetris_turn(&g, 1);
    is("to the wall", tetris_move(&g, -1), true);
    is("through the wall", tetris_move(&g, -1), false);
    is("off the wall", tetris_turn(&g, 1), true);
    is("... one to the right", place(&g), 20800);
    with(&g, I, 8, 0);
    tetris_turn(&g, 1);
    is("long, to the wall", tetris_move(&g, -2), true);
    is("long, off the wall", tetris_turn(&g, -1), true);
    is("long, ... two to the right", place(&g), 800);
    with(&g, I, WELL_ROWS - 2, 3);      // on the floor: up two rows
    is("long, off the floor", tetris_turn(&g, 1), true);
    is("long, ... up", place(&g), 10000 + (WELL_ROWS - 4) * 100 + 4);
}

static void lines(void) {
    static const int WORTH[] = { 0, 100, 300, 500, 800 };
    tetris_t g;
    for (int n = 1; n <= 4; n++) {
        with(&g, I, 4, 6);
        for (int r = 0; r < n; r++)
            fill(&g, WELL_ROWS - 1 - r, "#########.");
        fill(&g, WELL_ROWS - 1 - n, "#.........");
        tetris_turn(&g, 1);
        is("into the gap", tetris_move(&g, 1), true);
        int fell = tetris_bottom(&g) - g.row;
        tetris_drop(&g);
        is("lines", g.lines, n);
        is("their score", g.score, WORTH[n] + 2 * fell);
        is("what lay above", g.well[WELL_ROWS - 1][0], J);
        is("... has a gap still", g.well[WELL_ROWS - 1][1], NONE);
    }
    with(&g, O, 4, 0);
    g.lines = 9;
    fill(&g, WELL_ROWS - 1, "..########");
    tetris_drop(&g);
    is("ten lines, level", g.level, 2);
}

static void times(void) {
    for (int level = 1; level <= 15; level++)
        is("a level's time", tetris_level_ms(level),
           (long)(pow(0.8 - 0.007 * (level - 1), level - 1) * 1000 + 0.5));
    tetris_t g;
    with(&g, T, 4, 3);
    tetris_pass(&g, 999);
    is("before a second", g.row, 4);
    is("due", tetris_due(&g), 1);
    tetris_pass(&g, 1);
    is("after it", g.row, 5);
    tetris_pass(&g, 3500);
    is("three and a half more", g.row, 8);
    is("half of one left", tetris_due(&g), 500);
    with(&g, T, WELL_ROWS - 2, 3);      // on the floor
    for (int i = 0; i < LOCK_MOVES; i++) {
        tetris_pass(&g, LOCK_MS - 1);
        is("still falling", g.pieces, 1);
        tetris_move(&g, i & 1 ? 1 : -1);
    }
    tetris_pass(&g, LOCK_MS - 1);
    tetris_move(&g, -1);                // one move too many: no more time
    tetris_pass(&g, 1);
    is("stays at last", g.pieces, 2);
    is("... where it lay", g.well[WELL_ROWS - 1][2], T);
}

static void ends(void) {
    tetris_t g;
    tetris_start(&g, 7);
    int n = 0;
    while (!g.over && n++ < 100)
        tetris_drop(&g);
    is("a tower ends the game", g.over, true);
    int score = g.score;
    tetris_drop(&g);
    tetris_pass(&g, 100000);
    is("and nothing after", tetris_move(&g, 1) || tetris_turn(&g, 1) || tetris_down(&g) || g.score != score, false);
    for (uint32_t seed = 0; seed < 50; seed++) {        // each seven are all seven
        tetris_start(&g, seed);
        for (int bag = 0; bag < 3; bag++) {
            unsigned seen = 0;
            for (int i = 0; i < 7; i++) {
                seen |= 1u << g.piece;
                memset(g.well, 0, sizeof g.well);
                tetris_drop(&g);
            }
            is("seven pieces", seen, 0xfe);
        }
    }
}

// --- the player ------------------------------------------------------------------------------------

// How bad a well is: by its height, holes and unevenness, less its lines.
static float badness(const tetris_t *was, const tetris_t *g) {
    int high = 0, holes = 0, rough = 0, before = 0;
    for (int c = 0; c < WELL_COLS; c++) {
        int r = 0;
        while (r < WELL_ROWS && !g->well[r][c])
            r++;
        int h = WELL_ROWS - r;
        for (; r < WELL_ROWS; r++)
            holes += !g->well[r][c];
        high += h;
        if (c)
            rough += abs(h - before);
        before = h;
    }
    return 0.51f * (float)high + 0.36f * (float)holes + 0.18f * (float)rough -
           0.76f * (float)(g->lines - was->lines) + (g->over ? 1000.0f : 0.0f);
}

static void play(tetris_t *g) {
    static tetris_t best, tried;
    float least = 1e9f;
    for (int turn = 0; turn < 4; turn++)
        for (int left = 0; left < WELL_COLS; left++) {
            tried = *g;
            for (int i = 0; i < turn; i++)
                tetris_turn(&tried, 1);
            while (tetris_move(&tried, -1)) {}
            int i = 0;
            while (i < left && tetris_move(&tried, 1))
                i++;
            if (i < left)
                break;
            tetris_drop(&tried);
            float bad = badness(g, &tried);
            if (bad < least) {
                least = bad;
                best = tried;
            }
        }
    *g = best;
}

static uint32_t mix(uint32_t hash, const void *data, size_t n) {        // FNV-1a
    for (const uint8_t *p = data; n--; p++)
        hash = (hash ^ *p) * 16777619u;
    return hash;
}

static void show(const tetris_t *g) {
    for (int r = WELL_HIDDEN; r < WELL_ROWS; r++) {
        putchar('|');
        for (int c = 0; c < WELL_COLS; c++)
            putchar(".IOTSZJL"[g->well[r][c]]);
        puts("|");
    }
}

int main(int argc, char **argv) {
    int pieces = argc > 1 ? atoi(argv[1]) : 400;
    struct timeval a, b;
    shapes();
    turns();
    lines();
    times();
    ends();
    puts(failed ? "the cases: FAILED" : "the cases: passed");
    gettimeofday(&a, NULL);
    for (uint32_t seed = 1; seed <= 4; seed++) {
        static tetris_t g;
        uint32_t hash = 2166136261u;
        tetris_start(&g, seed * 2654435769u);
        while (!g.over && g.pieces <= pieces / 4) {
            play(&g);
            hash = mix(hash, g.well, sizeof g.well);
        }
        printf("game %u: %d pieces, %d lines, level %d, score %d, %08lx\n", (unsigned)seed, g.pieces - 1, g.lines,
               g.level, g.score, (unsigned long)hash);
        if (seed == 4)
            show(&g);
    }
    gettimeofday(&b, NULL);
    fprintf(stderr, "%d pieces in %ld ms\n", pieces,
            (long)(b.tv_sec - a.tv_sec) * 1000 + (long)(b.tv_usec - a.tv_usec) / 1000);
    return failed;
}
