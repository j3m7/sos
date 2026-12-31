// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tetris [-s <seed>] [-t]: the game, on SOS's full screen. -s plays the same pieces again; -t says at the end how
// long the calls for the screen took and how late the pieces fell.

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rules.h"
#include "screen.h"

#define SHADOW 0x80                     // in a cell to be shown: where the piece would come to lie

static const unsigned COLOR[] = {
    [I] = SCREEN_CYAN, [O] = SCREEN_YELLOW, [T] = SCREEN_MAGENTA, [S] = SCREEN_GREEN,
    [Z] = SCREEN_RED, [J] = SCREEN_BLUE, [L] = SCREEN_WHITE,
};

// --- time -------------------------------------------------------------------------------------------

// Since the board's start: the calendar may not be set yet, or be set in the middle of a game.
static long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

typedef struct { long n, sum, most; } times_t;
static times_t draws, late;

static void took(times_t *t, long long us) {
    t->n++;
    t->sum += (long)us;
    if (us > t->most)
        t->most = (long)us;
}

static void say(const char *what, const times_t *t) {
    if (t->n)
        printf("%s: %ld, %ld us on average, %ld at most\n", what, t->n, t->sum / t->n, t->most);
}

// --- the best score ---------------------------------------------------------------------------------

static const char *best_file(void) {
    static char path[200];
    const char *home = getenv("HOME");
    if (!home || strlen(home) > sizeof path - 20)
        return NULL;
    sprintf(path, "%s/.tetris", home);
    return path;
}

static int best_read(void) {
    char line[20] = "";
    const char *path = best_file();
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f)
        return 0;
    if (!fgets(line, sizeof line, f))
        line[0] = '\0';
    fclose(f);
    return atoi(line);
}

static void best_write(int score) {
    const char *path = best_file();
    FILE *f = path ? fopen(path, "w") : NULL;
    if (!f)
        return;                         // no home: only this game's
    fprintf(f, "%d\n", score);
    fclose(f);
}

// --- drawing ---------------------------------------------------------------------------------------

static void cell(unsigned what) {
    piece_t p = (piece_t)(what & ~SHADOW);
    if (!p)
        screen_text(SCREEN_DIM, " .");
    else if (what & SHADOW)
        screen_text(SCREEN_COLOR(COLOR[p]), "[]");
    else
        screen_text(SCREEN_ON(COLOR[p]), "  ");
}

static void beside(const tetris_t *g, int row, int best, const char *state) {
    static const char *const KEYS[] = {
        "left, right  move", "up, x        turn", "z            turn back", "down         faster", "space        drop",
        "p            pause", "q            quit",
    };
    char text[40] = "";
    unsigned how = 0;
    if (row == 1)
        sprintf(text, "score  %d", g->score), how = SCREEN_BOLD;
    else if (row == 2)
        sprintf(text, "best   %d", best);
    else if (row == 3)
        sprintf(text, "lines  %d", g->lines);
    else if (row == 4)
        sprintf(text, "level  %d", g->level);
    else if (row == 6)
        strcpy(text, "next");
    else if (row == 10)
        strcpy(text, state), how = SCREEN_BOLD | SCREEN_REVERSE;
    else if (row >= 12 && row < 19)
        strcpy(text, KEYS[row - 12]), how = SCREEN_DIM;
    screen_text(0, "   ");
    if (row == 7 || row == 8) {
        piece_t p = tetris_next(g);
        for (int c = 0; c < 4; c++)
            if (tetris_cell(p, 0, row - 7, c))
                cell(p);
            else
                screen_text(0, "  ");
    } else if (text[0]) {
        screen_text(how, text);
    }
}

static void picture(const tetris_t *g, int best, const char *state) {
    unsigned char shown[WELL_ROWS][WELL_COLS];
    memcpy(shown, g->well, sizeof shown);
    int bottom = g->over ? g->row : tetris_bottom(g);
    for (int pass = 0; pass < 2 && !g->over; pass++)
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++)
                if (tetris_cell(g->piece, g->turn, r, c))
                    shown[(pass ? g->row : bottom) + r][g->col + c] = (unsigned char)(g->piece | (pass ? 0 : SHADOW));
    for (int r = 0; r < WELL_ROWS - WELL_HIDDEN; r++) {
        screen_row(r);
        screen_text(0, "  |");
        for (int c = 0; c < WELL_COLS; c++)
            cell(shown[r + WELL_HIDDEN][c]);
        screen_text(0, "|");
        beside(g, r, best, state);
    }
    screen_row(WELL_ROWS - WELL_HIDDEN);
    screen_text(0, "  +--------------------+");
}

// --- the game --------------------------------------------------------------------------------------

int main(int argc, char **argv) {
    unsigned seed = (unsigned)now_us();
    int timed = 0, rows, cols;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) {
            timed = 1;
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            seed = (unsigned)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "usage: tetris [-s <seed>] [-t]\n");
            return 1;
        }
    }
    if (screen_open(&rows, &cols) < 0) {
        fprintf(stderr, "tetris: %s\n", errno == ENOTTY ? "it needs a terminal of its own"
                                        : errno == ENOSYS ? "this firmware has no full screen for programs"
                                                          : strerror(errno));
        return 1;
    }
    static tetris_t g;
    int best = best_read(), paused = 0, quit = 0, small = rows < 21 || cols < 24;
    tetris_start(&g, seed);
    long long last = now_us();
    while (!quit) {
        if (small) {
            screen_row(0);
            screen_text(0, "The window is too small.");
        } else {
            picture(&g, best, g.over ? " over: r again, q quit " : paused ? " paused " : "");
        }
        long long before = now_us();
        if (screen_show() < 0)
            break;
        long long after = now_us();
        took(&draws, after - before);
        int stands = paused || g.over || small, wait = -1;
        if (!stands) {
            wait = tetris_due(&g) - (int)((after - last) / 1000);
            if (wait < 0)
                wait = 0;
        }
        int key = screen_key(wait);
        if (key < 0)
            break;
        long long now = now_us();
        if (!stands) {
            if (key == SCREEN_NO_KEY)
                took(&late, now - after - (long long)wait * 1000);
            int ms = (int)((now - last) / 1000);
            tetris_pass(&g, ms);
            last += (long long)ms * 1000;
        } else {
            last = now;                 // no time passes in the game
        }
        if (key == SCREEN_RESIZED) {
            screen_size(&rows, &cols);
            small = rows < 21 || cols < 24;
        } else if (key == 'q' || key == 'Q' || key == 0x03) {
            quit = key == 0x03 ? 130 : 1;
        } else if (key == 'p' && !g.over) {
            paused = !paused;
        } else if (key == 'r' && g.over) {
            tetris_start(&g, seed = seed * 1103515245u + 12345u);
        } else if (!stands) {
            if (key == SCREEN_LEFT)
                tetris_move(&g, -1);
            else if (key == SCREEN_RIGHT)
                tetris_move(&g, 1);
            else if (key == SCREEN_UP || key == 'x')
                tetris_turn(&g, 1);
            else if (key == 'z')
                tetris_turn(&g, -1);
            else if (key == SCREEN_DOWN)
                tetris_down(&g);
            else if (key == ' ')
                tetris_drop(&g);
        }
        if (g.over && g.score > best)
            best_write(best = g.score);
    }
    int error = quit ? 0 : errno;
    screen_close();
    if (g.score > best)
        best_write(g.score);
    if (error) {
        fprintf(stderr, "tetris: %s\n", strerror(error));
        return 1;
    }
    printf("score %d, %d lines, level %d\n", g.score, g.lines, g.level);
    if (timed) {
        say("frames drawn", &draws);
        say("waits that ended by time, how late", &late);
    }
    return quit == 130 ? 130 : 0;
}
