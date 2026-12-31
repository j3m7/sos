// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The whole terminal for a program: it says what each row shows, and reads single keys. SOS keeps the rows, sends
// the terminal those that changed, and gives it back however the program ends. While it is open, what the program
// prints isn't shown, and standard input can't be read. fflush(stdout) before opening it: what is still in the
// buffer then isn't shown either if it goes out meanwhile.
//
//     int rows, cols;
//     if (screen_open(&rows, &cols) < 0) { perror("screen"); return 1; }
//     screen_row(0);
//     screen_text(SCREEN_BOLD | SCREEN_COLOR(SCREEN_RED), "Hello");
//     screen_text(0, ", press a key");
//     int key = screen_key(-1);
//     screen_close();
//
// What fails gives -1 and errno: ENOTTY without a terminal of its own (a pipe, `&`), ENOSYS on older firmware.

#ifndef SCREEN_H
#define SCREEN_H

enum { SCREEN_BLACK = 1, SCREEN_RED, SCREEN_GREEN, SCREEN_YELLOW, SCREEN_BLUE, SCREEN_MAGENTA, SCREEN_CYAN, SCREEN_WHITE };
#define SCREEN_BOLD      0x0001u
#define SCREEN_DIM       0x0002u
#define SCREEN_UNDERLINE 0x0004u
#define SCREEN_REVERSE   0x0008u
#define SCREEN_COLOR(c)  ((unsigned)(c) << 4)
#define SCREEN_ON(c)     ((unsigned)(c) << 8)           // the background

// A key is its character (Enter '\r', Tab '\t', Backspace 0x7f or '\b', Ctrl-A 1), or one of these; a character past
// ASCII is SCREEN_CHAR + its code point. Skip a key you don't know. Ctrl-C comes as 0x03: answer it, by ending as a
// rule. One that isn't taken for 5 seconds ends the program, and Ctrl-\, which never comes, ends it at once.
enum {
    SCREEN_NO_KEY = 0,                  // the time is over
    SCREEN_UP = 0x100, SCREEN_DOWN, SCREEN_RIGHT, SCREEN_LEFT, SCREEN_HOME, SCREEN_END, SCREEN_INSERT, SCREEN_DELETE,
    SCREEN_PGUP, SCREEN_PGDN,
    SCREEN_CHAR = 0x01000000,
    SCREEN_RESIZED = 0x02000000,        // screen_size() has the new size: draw every row again
};

int screen_open(int *rows, int *cols);
void screen_size(int *rows, int *cols);
void screen_row(int row);                               // from 0: what follows is that row, which was empty before
void screen_text(unsigned attributes, const char *text);
void screen_cursor(int row, int col);                   // shown there; hidden with a row below 0, as at first
int screen_show(void);                                  // what was drawn since the last one
int screen_key(int ms);                                 // shows it too, then waits: ms at most, below 0 for ever
int screen_close(void);

#endif
