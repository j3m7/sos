// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/lineedit.c's renderer under random edits (docs/design/line-editing.md §6): what it
// sends goes to tests/vt_model.h, and after every edit the screen must show the prompt and the
// line, with the cursor where the next character would go, and the row the renderer reports must
// be the cursor's. Input: [width - 4][prompt length][operations as fuzz_lineedit's...]; every
// 16th operation erases and draws the line again (shell_hide_input/show_input).

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "shell/lineedit.h"

#define VT_ROWS 96
#define VT_COLS 84
#define VT_CELL 48
#include "../vt_model.h"
#include "fuzz.h"

static const char *const chars[] = {
    "a", " ", "/", ".", "Z", "\xc3\xa9", "\xe6\xbc\xa2", "\xcc\x81", "\xf0\x9f\x98\x80",
};
#define NCHARS (sizeof(chars) / sizeof(chars[0]))

static vt_t vt, ref;

static void to_vt(void *ctx, lineedit_kind_t kind, const char *s, size_t n) {
    (void)ctx;
    (void)kind;
    vt_feed(&vt, s, n);
}

static void check(const char *prompt, const lineedit_t *le, unsigned width, unsigned row) {
    static char got[4096], want[4096];
    if (vt.broken)
        return;                                 // ran off the model (a cell too full): no verdict
    vt_text(&vt, got, sizeof(got));
    size_t pl = strlen(prompt);
    memcpy(want, prompt, pl);
    memcpy(want + pl, le->text, le->len);
    want[pl + le->len] = '\0';
    if (strcmp(got, want) != 0)
        abort();
    vt_init(&ref, width);
    vt_feed(&ref, prompt, pl);
    vt_feed(&ref, le->text, le->cursor);
    unsigned r1, c1, r2, c2;
    vt_cursor(&vt, &r1, &c1);
    vt_cursor(&ref, &r2, &c2);
    if (!ref.broken && (r1 != r2 || c1 != c2 || row != r1))
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    unsigned width = 4 + fuzz_byte(&data, &size) % 80;
    unsigned plen = fuzz_byte(&data, &size) % (width * 2 < 160 ? width * 2 : 160);
    char prompt[161];
    memset(prompt, '>', plen);
    prompt[plen] = '\0';
    lineedit_t le;
    memset(&le, 0, sizeof(le));
    vt_init(&vt, width);
    vt_feed(&vt, prompt, plen);
    unsigned row = lineedit_draw(lineedit_view(&le), plen, width, to_vt, NULL);
    check(prompt, &le, width, row);
    unsigned ops = 0;
    while (size) {
        lineedit_t before = le;
        uint8_t op = fuzz_byte(&data, &size);
        switch (op & 0x0f) {
        case 0: case 1: case 2: {
            const char *c = chars[fuzz_byte(&data, &size) % NCHARS];
            unsigned reps = (fuzz_byte(&data, &size) & 7) + 1;
            for (unsigned r = 0; r < reps; r++)     // one batch, one render
                lineedit_insert(&le, c, strlen(c));
            break;
        }
        case 3:  lineedit_left(&le); break;
        case 4:  lineedit_right(&le); break;
        case 5:  lineedit_word_left(&le); break;
        case 6:  lineedit_word_right(&le); break;
        case 7:  op & 0x10 ? lineedit_home(&le) : lineedit_end(&le); break;
        case 8:  lineedit_backspace(&le); break;
        case 9:  lineedit_delete(&le); break;
        case 10: lineedit_kill_word_back_ws(&le); break;
        case 11: lineedit_kill_word_back(&le); break;
        case 12: lineedit_kill_word_forward(&le); break;
        case 13: op & 0x10 ? lineedit_kill_to_start(&le) : lineedit_kill_to_end(&le); break;
        case 14: lineedit_yank(&le); break;
        default: lineedit_clear(&le); break;
        }
        if (++ops % 16 == 0) {                  // hide and show again
            lineedit_erase(row, to_vt, NULL);
            vt_feed(&vt, prompt, plen);
            row = lineedit_draw(lineedit_view(&le), plen, width, to_vt, NULL);
        } else {
            row = lineedit_render(lineedit_view(&before), lineedit_view(&le), plen, width, to_vt,
                                  NULL);
        }
        check(prompt, &le, width, row);
    }
    return 0;
}
