// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See view.h. screen_draw() writes for a terminal, and only a few sequences: they become the rows of a draw
// (src/edit/taskscreen_abi.h) here.

#include "view.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/heaptag.h"
#include "edit/prompt.h"
#include "edit/taskscreen_abi.h"

static char scratch[SCREEN_ROW_BYTES];          // the row being drawn
static uint8_t draw[SOS_SCREEN_DATA];
static size_t len = SOS_SCREEN_HEAD, row_at;    // row_at: where the row being written starts; 0: none
static int cursor_row, cursor_col;
static bool cursor_shown;
static int draw_error;

static screen_t *shown;                         // the one on the terminal
static int n_rows, n_cols;
static struct { uint16_t rows, cols; uint32_t key[SOS_SCREEN_KEYS_MAX]; } got;
static uint32_t keys[4 * SOS_SCREEN_KEYS_MAX];    // those of some answers
static int n_keys, next_key;
static unsigned char rest[3];                   // of a character's bytes
static int n_rest;

static int ask(int number, const void *a, unsigned b, unsigned c) {
    register int r0 __asm__("r0") = (int)(uintptr_t)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    if (r0 >= 0)
        return r0;
    errno = -r0;
    return -1;
}

static void put16(uint8_t *to, unsigned v) {
    to[0] = (uint8_t)v;
    to[1] = (uint8_t)(v >> 8);
}

// --- what is drawn ---------------------------------------------------------------------------------------

static void send(size_t bytes, bool whole) {
    draw[0] = (uint8_t)((whole ? SOS_SCREEN_DRAW_END : 0) | (cursor_shown ? SOS_SCREEN_DRAW_CURSOR : 0));
    put16(draw + 1, (unsigned)cursor_row);
    put16(draw + 3, (unsigned)cursor_col);
    if (ask(SOS_CALL_SCREEN_DRAW, draw, (unsigned)bytes, 0) < 0 && !draw_error)
        draw_error = errno;
}

static void end_row(void) {
    if (row_at)
        put16(draw + row_at + 2, (unsigned)(len - row_at - SOS_SCREEN_ROW_HEAD));
    row_at = 0;
}

// Room for `more` bytes: the rows before this one go out if it has to be. False: this row alone is too long.
static bool room(size_t more) {
    if (len + more <= sizeof draw)
        return true;
    size_t from = row_at ? row_at : len, own = len - from;
    if (from == SOS_SCREEN_HEAD)
        return false;
    send(from, false);
    memmove(draw + SOS_SCREEN_HEAD, draw + from, own);
    len = SOS_SCREEN_HEAD + own;
    if (row_at)
        row_at = SOS_SCREEN_HEAD;
    return len + more <= sizeof draw;
}

static void start_row(int row) {
    end_row();
    room(SOS_SCREEN_ROW_HEAD);
    row_at = len;
    put16(draw + len, (unsigned)row);
    len += SOS_SCREEN_ROW_HEAD;
}

static void attributes(unsigned a) {
    if (!row_at || !room(3))
        return;
    draw[len] = SOS_SCREEN_ATTR;
    put16(draw + len + 1, a);
    len += 3;
}

// The sequences of screen.c and of the rows of the list, the pager and the editor: ESC [ numbers letter.
static void sequence(char letter, const int *n, int count, bool question) {
    static const uint8_t flag[8] = { [1] = SOS_SCREEN_A_BOLD, [2] = SOS_SCREEN_A_DIM, [4] = SOS_SCREEN_A_UNDERLINE,
                                     [7] = SOS_SCREEN_A_REVERSE };
    static unsigned a;
    if (letter == 'H') {
        cursor_row = n[0] ? n[0] - 1 : 0;
        cursor_col = n[1] ? n[1] - 1 : 0;
        end_row();
        a = 0;
    } else if (letter == 'K') {                 // the row from here on: every row starts so
        start_row(cursor_row);
    } else if (letter == 'J') {                 // every row of the screen comes again; those below it don't
        for (int r = shown->rows; r < n_rows; r++)
            start_row(r);
        end_row();
    } else if (letter == 'm') {
        for (int i = 0; i < count; i++)
            a = n[i] > 0 && n[i] < 8 ? a | flag[n[i]] : 0;
        attributes(a);
    } else if (question) {                      // ?25h, ?25l
        cursor_shown = letter == 'h';
    }
}

static void terminal(const char *s, size_t bytes) {
    static int n[4], count, state;              // state: 1 after ESC, 2 in the numbers
    static bool question;
    for (size_t i = 0; i < bytes; i++) {
        char c = s[i];
        if (c == 0x1b) {
            state = 1;
        } else if (state == 1) {
            memset(n, 0, sizeof n);
            count = 1;
            question = false;
            state = c == '[' ? 2 : 0;
        } else if (state == 2) {
            if (c == '?')
                question = true;
            else if (c == ';')
                count += count < 4;
            else if (c >= '0' && c <= '9')
                n[count - 1] = n[count - 1] * 10 + (c - '0');
            else {
                sequence(c, n, count, question);
                state = 0;
            }
        } else if (row_at && room(1)) {
            draw[len++] = (uint8_t)c;
        }
    }
}

static int show(screen_t *s) {
    static char out[512];
    if (screen_drawn(s))
        return 0;
    draw_error = 0;
    while (!screen_drawn(s))
        terminal(out, screen_draw(s, out, sizeof out));
    end_row();
    send(len, true);
    len = SOS_SCREEN_HEAD;
    if (!draw_error)
        return 0;
    errno = draw_error;
    return -1;
}

// --- the screen and its keys -----------------------------------------------------------------------------

int view_open(void) {
    if (ask(SOS_CALL_SCREEN_OPEN, &got, 4, 0) < 0)
        return -1;
    n_rows = got.rows;
    n_cols = got.cols;
    n_keys = next_key = n_rest = 0;
    shown = NULL;
    return 0;
}

int view_close(void) {
    shown = NULL;
    return ask(SOS_CALL_SCREEN_CLOSE, NULL, 0, 0);
}

int view_rows(void) { return n_rows; }
int view_cols(void) { return n_cols; }

uint64_t view_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// A key of the call as keys.h has it, or KEYS_NONE for one it doesn't.
static int key_of(uint32_t k) {
    if (k < 0x80)
        return (int)k;
    if (k == SOS_KEY_RESIZE)
        return KEY_RESIZED;
    if (k >= SOS_KEY_UP && k <= SOS_KEY_CTRL_END)
        return (int)k;                          // the same numbers: checked below
    if (k >= SOS_KEY_SHIFT_UP && k <= SOS_KEY_SHIFT_CTRL_END)
        return (int)(k - SOS_KEY_SHIFT_UP) + KEY_SHIFT_UP;
    if (k < SOS_KEY_CHAR + 0x80 || k > SOS_KEY_CHAR + 0x10ffff)
        return KEYS_NONE;
    uint32_t c = k - SOS_KEY_CHAR;
    n_rest = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    for (int i = 0; i < n_rest; i++)            // the last byte first: they are taken from the end
        rest[i] = (unsigned char)(0x80 | (c >> (6 * i) & 0x3f));
    return (int)((n_rest == 1 ? 0xc0 : n_rest == 2 ? 0xe0 : 0xf0) | c >> (6 * n_rest));
}

_Static_assert((int)SOS_KEY_UP == KEY_UP && (int)SOS_KEY_PGDN == KEY_PGDN && (int)SOS_KEY_CTRL_LEFT == KEY_WORD_LEFT &&
               (int)SOS_KEY_ALT_BACKSPACE == KEY_WORD_BACKSPACE && (int)SOS_KEY_CTRL_END == KEY_CTRL_END &&
               SOS_KEY_SHIFT_CTRL_END - SOS_KEY_SHIFT_UP == KEY_SHIFT_CTRL_END - KEY_SHIFT_UP, "the keys' numbers");

static bool ctrl_c_ends, in_turn, interrupted;

void view_ctrl_c_ends(void) { ctrl_c_ends = true; }
const char *prompt_stop_key(void) { return ctrl_c_ends ? "Ctrl-G" : "Ctrl-C"; }
bool view_interrupted(void) { return interrupted; }
void view_ctrl_c_in_turn(bool on) { in_turn = on; }

static int was_interrupted(void) {
    interrupted = true;
    errno = EINTR;
    return VIEW_FAILED;
}

// Another screen than before, or the same one started again: the first key for it is its size.
static bool is_new(screen_t *s) {
    if (s == shown && s->row == scratch)
        return false;
    shown = s;
    screen_set_row(s, scratch, SCREEN_COLS_MAX);
    screen_new_terminal(s);
    return true;
}

// The keys there are behind those at `keys`, waiting for one at most `ms`. How many; below 0: errno.
static int more_keys(unsigned ms) {
    int n = ask(SOS_CALL_SCREEN_KEY, &got, sizeof got, ms);
    if (n < 0)
        return n_keys = next_key = 0, n;
    n_rows = got.rows;
    n_cols = got.cols;
    memcpy(keys + n_keys, got.key, (size_t)n * sizeof keys[0]);
    n_keys += n;
    return n;
}

// *skipped: SOS gave a key that isn't known here, from newer firmware.
static int key_or_skip(screen_t *s, int ms, bool *skipped) {
    if (interrupted)
        return was_interrupted();
    if (is_new(s))
        return KEY_RESIZED;
    if (n_rest)
        return rest[--n_rest];
    // Not after each key of a paste: once for an answer's worth, and always before it asks for more, so before it waits.
    if (next_key == n_keys || next_key % SOS_SCREEN_KEYS_MAX == 0) {
        if (show(s) < 0)
            return VIEW_FAILED;
    } else if (!screen_drawn(s) && s->begin && !s->from) {
        s->begin(s->ctx);               // the rows follow the cursor at every key: the same ones are there in the end
    }
    if (next_key == n_keys) {
        n_keys = next_key = 0;
        int n;
        do {        // a Ctrl-C that ends the program may be behind more keys than an answer has
            n = more_keys(n_keys ? 0 : ms < 0 ? SOS_SCREEN_FOREVER : (unsigned)ms);
            if (n < 0)
                return VIEW_FAILED;
        } while (n == SOS_SCREEN_KEYS_MAX && ctrl_c_ends && !in_turn && n_keys + n <= (int)(sizeof keys / sizeof keys[0]));
        if (!n_keys)
            return KEYS_NONE;
    }
    if (ctrl_c_ends)
        for (int i = next_key; i < (in_turn ? next_key + 1 : n_keys); i++)
            if (keys[i] == 0x03)
                return was_interrupted();
    int key = key_of(keys[next_key++]);
    *skipped = key == KEYS_NONE;
    return key;
}

int view_key(screen_t *s, int ms) {
    bool skipped;
    int key;
    do {
        skipped = false;
        key = key_or_skip(s, ms, &skipped);
    } while (skipped);
    return key;
}

#define KEYS_ROOM (int)(sizeof keys / sizeof keys[0])

// Keys looked through for one that stops a search, and kept behind those at `keys`; what doesn't fit is lost. *stop: the first such
// key, or 0; what came before it is dropped. A new size isn't kept unless there is a stop: it changes no other key's place.
static void sift(const uint32_t *k, int n, uint32_t *stop, bool *resized) {
    for (int i = 0; i < n; i++) {
        if (!*stop && (k[i] == 0x03 || k[i] == 0x07)) {
            *stop = k[i];
            n_keys = n_rest = 0;
            if (*resized)
                keys[n_keys++] = SOS_KEY_RESIZE;
        } else if (!*stop && k[i] == SOS_KEY_RESIZE) {
            *resized = true;
        } else if (n_keys < KEYS_ROOM) {
            keys[n_keys++] = k[i];
        }
    }
}

int view_key_stop(screen_t *s) {
    if (interrupted)
        return was_interrupted();
    if (is_new(s))
        return KEY_RESIZED;
    if (show(s) < 0)
        return VIEW_FAILED;
    int first = next_key, held = n_keys - next_key;
    uint32_t stop = 0;
    bool resized = false;
    n_keys = next_key = 0;
    sift(keys + first, held, &stop, &resized);
    if (!stop) {                // also with no room left: a stop has to get through
        int n = ask(SOS_CALL_SCREEN_KEY, &got, sizeof got, 0);
        if (n < 0)
            return n_keys = 0, VIEW_FAILED;
        n_rows = got.rows;
        n_cols = got.cols;
        sift(got.key, n, &stop, &resized);
    }
    if (stop == 0x03 && ctrl_c_ends)
        return was_interrupted();
    if (stop)
        return (int)stop;
    if (resized)
        return KEY_RESIZED;
    if (!n_keys || n_rest || (keys[0] != 'q' && keys[0] != 'Q' && keys[0] != 0x11 && keys[0] != 0x18))
        return KEYS_NONE;
    return (int)keys[next_key++];
}

// --- what the three need of the firmware -------------------------------------------------------------------

// A program has one kind of memory.
void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) { return (void)tag, (void)cls, malloc(n); }
void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n) { return (void)tag, (void)cls, malloc(n); }
void heap_release(heap_tag_t tag, void *p) { (void)tag, free(p); }
bool heap_pool_ready(heap_pool_t pool) { return (void)pool, true; }
