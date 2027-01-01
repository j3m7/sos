// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The typed line and the status row of libscreen.h. Pure C, host tested with irc's screen (tests/test_irc_view.c).

#include "libscreen.h"

#include <string.h>

#include "core/utf8cut.h"
#include "edit/screen.h"
#include "shell/keys.h"
#include "shell/termtext.h"

#define CTRL(c) ((c) & 0x1f)

// --- a typed line ------------------------------------------------------------------------------------

void ui_line_init(ui_line_t *l, size_t max) {
    memset(l, 0, sizeof(*l));
    lineedit_limit(&l->edit, max ? max : 1);        // 0 would be no limit, and the caller's block has one byte
}

// A typed byte: a character goes in once it is whole, if a terminal shows it as itself.
static void type(ui_line_t *l, unsigned char c) {
    if (!utf8_continuation((char)c))
        l->part_len = 0;
    else if (!l->part_len)
        return;
    l->part[l->part_len++] = c;
    if (l->part_len < utf8_seq_len((char)l->part[0]))
        return;
    char out[2 * sizeof(l->part) + 4];
    termtext_t t = TERMTEXT_INIT;
    size_t n = termtext_filter(&t, l->part, l->part_len, out);
    if (n == l->part_len && !memcmp(out, l->part, n))
        lineedit_insert(&l->edit, out, n);
    l->part_len = 0;
}

bool ui_line_key(ui_line_t *l, int key) {
    lineedit_t *e = &l->edit;
    switch (keys_unshift(key)) {
    case KEY_LEFT: case CTRL('B'):  lineedit_left(e); break;
    case KEY_RIGHT: case CTRL('F'): lineedit_right(e); break;
    case KEY_WORD_LEFT:             lineedit_word_left(e); break;
    case KEY_WORD_RIGHT:            lineedit_word_right(e); break;
    case KEY_HOME: case CTRL('A'):  lineedit_home(e); break;
    case KEY_END: case CTRL('E'):   lineedit_end(e); break;
    case 0x7f: case CTRL('H'):      lineedit_backspace(e); break;
    case KEY_DELETE: case CTRL('D'): lineedit_delete(e); break;
    case CTRL('T'):                 lineedit_transpose(e); break;
    case CTRL('W'):                 lineedit_kill_word_back_ws(e); break;
    case KEY_WORD_BACKSPACE:        lineedit_kill_word_back(e); break;
    case KEY_WORD_DELETE:           lineedit_kill_word_forward(e); break;
    case CTRL('U'):                 lineedit_kill_to_start(e); break;
    case CTRL('K'):                 lineedit_kill_to_end(e); break;
    case CTRL('Y'):                 lineedit_yank(e); break;
    default:
        if (key < 0x20 || key > 0xff)
            return false;
        type(l, (unsigned char)key);
        break;
    }
    return true;
}

bool ui_line_text(const ui_line_t *l, char *out) {
    memcpy(out, l->edit.text, l->edit.len);
    out[l->edit.len] = '\0';
    return !l->edit.lost;
}

void ui_line_clear(ui_line_t *l) {
    lineedit_clear(&l->edit);
    l->left = 0;
}

bool ui_line_empty(const ui_line_t *l) {
    return !l->edit.len;
}

int ui_line_cursor(ui_line_t *l, const char *prompt, size_t cols) {
    size_t before = strlen(prompt), room = cols > before + 1 ? cols - before - 1 : 1;    // without the cursor's own column
    size_t col = lineedit_columns(&l->edit, 0, l->edit.cursor);
    if (col < l->left)
        l->left = col > room / 2 ? col - room / 2 : 0;
    if (col > l->left + room)
        l->left = col - room / 2;
    return (int)(before + col - l->left + 1);
}

size_t ui_line_row(const ui_line_t *l, const char *prompt, char *out, size_t n, size_t cols) {
    size_t used;
    n = screen_put_text(out, n, prompt, cols, &used);
    return screen_text(out, n, (const unsigned char *)l->edit.text, l->edit.len, l->left, cols - used);
}

// --- a status row ------------------------------------------------------------------------------------

size_t ui_status_row(char *out, size_t n, size_t cols, const char *left, const char *right) {
    size_t rused, used;
    screen_put_text(NULL, 0, right, cols, &rused);
    n = screen_put(out, n, "\x1b[7m", 4);
    n = screen_put_text(out, n, left, cols - rused, &used);
    for (; used < cols - rused; used++)
        out[n++] = ' ';
    n = screen_put_text(out, n, right, rused, NULL);
    return screen_put(out, n, "\x1b[m", 3);
}
