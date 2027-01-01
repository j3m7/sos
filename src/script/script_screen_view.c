// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.screen's rows and keys on core 0. See script_screen_view.h.

#include "script/script_screen_view.h"

#include <string.h>

#include "core/heaptag.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "shell/keys.h"

// Reads each byte once.
static unsigned get16(const volatile uint8_t *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

// Row r's text becomes these n bytes: its block grows if it must (never shrinks while the screen
// is open, as most rows keep their length from frame to frame).
static bool set_row(lsv_row_t *row, const uint8_t *text, size_t n) {
    if (n > row->cap) {
        char *t = heap_realloc_reserved(HEAP_EDIT, row->text, n);
        if (!t)
            return false;
        row->text = t;
        row->cap = (uint16_t)n;
    }
    if (n)
        memcpy(row->text, text, n);
    row->len = (uint16_t)n;
    return true;
}

int lsv_draw(lsv_t *v, const uint8_t *data, size_t len, int rows, int cols, bool *end) {
    *end = false;
    if (len < SOS_SCREEN_HEAD)
        return SOS_EINVAL;
    unsigned flags = *(const volatile uint8_t *)data;
    if (flags & ~(unsigned)SOS_SCREEN_DRAW_KNOWN)
        return SOS_EINVAL;
    v->crow = (int)get16(data + 1);
    v->ccol = (int)get16(data + 3);
    v->cshown = (flags & SOS_SCREEN_DRAW_CURSOR) != 0;
    size_t i = SOS_SCREEN_HEAD;
    while (i < len) {
        if (len - i < SOS_SCREEN_ROW_HEAD) {
            return SOS_EINVAL;
        }
        unsigned r = get16(data + i), n = get16(data + i + 2);
        i += SOS_SCREEN_ROW_HEAD;
        if (n > len - i) {
            return SOS_EINVAL;
        }
        size_t keep = n < LSV_ROW_MAX(cols) ? n : LSV_ROW_MAX(cols);
        if ((int)r < rows && r < SCREEN_ROWS_MAX && !set_row(&v->row[r], data + i, keep)) {
            return SOS_ENOMEM;
        }
        i += n;
    }
    *end = (flags & SOS_SCREEN_DRAW_END) != 0;
    return 0;
}

// --- rendering -----------------------------------------------------------------------------------

#define SGR_MAX 24                  // ESC [ 0 ; 1 ; 2 ; 4 ; 7 ; 3 x ; 4 x m, and a margin

static size_t sgr(char *out, size_t n, unsigned a) {
    char s[SGR_MAX];
    size_t k = 0;
    s[k++] = '\x1b';
    s[k++] = '[';
    s[k++] = '0';
    static const struct {
        unsigned bit;
        char code;
    } flag[] = {
        {SOS_SCREEN_A_BOLD, '1'},
        {SOS_SCREEN_A_DIM, '2'},
        {SOS_SCREEN_A_UNDERLINE, '4'},
        {SOS_SCREEN_A_REVERSE, '7'},
    };
    for (size_t i = 0; i < sizeof(flag) / sizeof(flag[0]); i++)
        if (a & flag[i].bit) {
            s[k++] = ';';
            s[k++] = flag[i].code;
        }
    unsigned fg = (a >> SOS_SCREEN_A_FG_SHIFT) & 0xf, bg = (a >> SOS_SCREEN_A_BG_SHIFT) & 0xf;
    if (fg >= 1 && fg <= 8) {
        s[k++] = ';';
        s[k++] = '3';
        s[k++] = (char)('0' + fg - 1);
    }
    if (bg >= 1 && bg <= 8) {
        s[k++] = ';';
        s[k++] = '4';
        s[k++] = (char)('0' + bg - 1);
    }
    s[k++] = 'm';
    return screen_put(out, n, s, k);
}

size_t lsv_render(const lsv_t *v, int r, int cols, char *out) {
    size_t n = screen_row_start(r, out);
    if (r < 0 || r >= SCREEN_ROWS_MAX)
        return n;
    const lsv_row_t *row = &v->row[r];
    const unsigned char *t = (const unsigned char *)row->text;
    // Every unit and switch must leave room for the closing ESC [ m: a row whose switches crowd
    // its columns stops early rather than outgrow the scratch.
    size_t limit = SCREEN_ROW_BYTES_FOR(cols) - 3;
    unsigned attr = 0, shown = 0;           // as the script set it, and as the terminal has it
    size_t i = 0, col = 0;
    while (i < row->len && col < (size_t)cols) {
        if (t[i] == SOS_SCREEN_ATTR) {
            attr = i + 2 < row->len ? (unsigned)t[i + 1] | (unsigned)t[i + 2] << 8 : 0;
            i += 3;
            continue;
        }
        const unsigned char *z = memchr(t + i, SOS_SCREEN_ATTR, row->len - i);
        size_t seg = z ? (size_t)(z - t) : row->len;
        while (i < seg && col < (size_t)cols) {
            unit_t u = screen_unit(t + i, seg - i, col);
            size_t need = (u.len > u.width ? u.len : u.width) + (attr != shown ? SGR_MAX : 0);
            if (n + need > limit)
                goto done;
            if (attr != shown) {
                n = sgr(out, n, attr);
                shown = attr;
            }
            n = screen_unit_out(out, n, t + i, u, col, 0, (size_t)cols);
            i += u.len;
            col += u.width;
        }
        i = seg;
    }
done:
    if (shown)
        n = screen_put(out, n, "\x1b[m", 3);
    return n;
}

// --- keys ----------------------------------------------------------------------------------------

static void push(lsv_t *v, uint32_t k) {
    if (v->khead - v->ktail >= LSV_KEYS) {
        v->lost++;
        if (k != 0x03)
            return;                         // the script isn't reading: dropped
        v->khead--;                         // ... but Ctrl-C, for the last one
    }
    v->keys[v->khead++ % LSV_KEYS] = k;
}

// The numbers are the tasks' for good (edit/taskscreen_abi.h); keys.h's change with every new key.
uint32_t lsv_key_code(int key) {
    static const struct {
        int key;
        uint32_t code;
    } CODE[] = {
        {KEY_UP, SOS_KEY_UP}, {KEY_DOWN, SOS_KEY_DOWN}, {KEY_RIGHT, SOS_KEY_RIGHT}, {KEY_LEFT, SOS_KEY_LEFT},
        {KEY_HOME, SOS_KEY_HOME}, {KEY_END, SOS_KEY_END}, {KEY_INSERT, SOS_KEY_INSERT},
        {KEY_DELETE, SOS_KEY_DELETE}, {KEY_PGUP, SOS_KEY_PGUP}, {KEY_PGDN, SOS_KEY_PGDN},
        {KEY_WORD_LEFT, SOS_KEY_CTRL_LEFT}, {KEY_WORD_RIGHT, SOS_KEY_CTRL_RIGHT},
        {KEY_WORD_DELETE, SOS_KEY_ALT_D}, {KEY_WORD_BACKSPACE, SOS_KEY_ALT_BACKSPACE},
        {KEY_CTRL_HOME, SOS_KEY_CTRL_HOME}, {KEY_CTRL_END, SOS_KEY_CTRL_END},
        {KEY_SHIFT_UP, SOS_KEY_SHIFT_UP}, {KEY_SHIFT_DOWN, SOS_KEY_SHIFT_DOWN},
        {KEY_SHIFT_RIGHT, SOS_KEY_SHIFT_RIGHT}, {KEY_SHIFT_LEFT, SOS_KEY_SHIFT_LEFT},
        {KEY_SHIFT_HOME, SOS_KEY_SHIFT_HOME}, {KEY_SHIFT_END, SOS_KEY_SHIFT_END},
        {KEY_SHIFT_PGUP, SOS_KEY_SHIFT_PGUP}, {KEY_SHIFT_PGDN, SOS_KEY_SHIFT_PGDN},
        {KEY_SHIFT_WORD_LEFT, SOS_KEY_SHIFT_CTRL_LEFT}, {KEY_SHIFT_WORD_RIGHT, SOS_KEY_SHIFT_CTRL_RIGHT},
        {KEY_SHIFT_CTRL_HOME, SOS_KEY_SHIFT_CTRL_HOME}, {KEY_SHIFT_CTRL_END, SOS_KEY_SHIFT_CTRL_END},
    };
    for (size_t i = 0; i < sizeof(CODE) / sizeof(CODE[0]); i++)
        if (CODE[i].key == key)
            return CODE[i].code;
    return 0;
}

void lsv_key(lsv_t *v, int key) {
    if (key < 0)
        return;
    if (key >= 0x100) {                     // KEY_*: a character under way is abandoned
        v->need = 0;
        uint32_t code = lsv_key_code(key);
        if (code)
            push(v, code);
        return;
    }
    unsigned c = (unsigned)key;
    if (v->need && (c & 0xc0) == 0x80) {
        v->cp = v->cp << 6 | (c & 0x3f);
        if (--v->need == 0 && v->cp >= 0x80 && v->cp < 0x110000 &&
            !(v->cp >= 0xd800 && v->cp < 0xe000))
            push(v, SOS_KEY_CHAR + v->cp);
        return;
    }
    v->need = 0;                            // a character cut short is dropped
    if (c < 0x80) {
        push(v, c);
    } else if ((c & 0xe0) == 0xc0 && c >= 0xc2) {
        v->cp = c & 0x1f;
        v->need = 1;
    } else if ((c & 0xf0) == 0xe0) {
        v->cp = c & 0x0f;
        v->need = 2;
    } else if ((c & 0xf8) == 0xf0 && c <= 0xf4) {
        v->cp = c & 0x07;
        v->need = 3;
    }
}

void lsv_resized(lsv_t *v) {
    push(v, SOS_KEY_RESIZE);
}

int lsv_take(lsv_t *v, uint32_t *out, int max) {
    int n = 0;
    while (n < max && v->ktail != v->khead)
        out[n++] = v->keys[v->ktail++ % LSV_KEYS];
    return n;
}

bool lsv_has_keys(const lsv_t *v) {
    return v->ktail != v->khead;
}

unsigned lsv_waiting(const lsv_t *v) {
    return v->khead - v->ktail;
}

bool lsv_full(const lsv_t *v) {
    return lsv_waiting(v) >= LSV_KEYS_FULL;
}

bool lsv_has_key(const lsv_t *v, uint32_t k) {
    for (uint32_t i = v->ktail; i != v->khead; i++)
        if (v->keys[i % LSV_KEYS] == k)
            return true;
    return false;
}

void lsv_free(lsv_t *v) {
    for (int r = 0; r < SCREEN_ROWS_MAX; r++) {
        heap_release(HEAP_EDIT, v->row[r].text);
        v->row[r] = (lsv_row_t){0};
    }
}
