// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/lineedit.c driven by random edits (docs/design/line-editing.md §6). Input: a stream
// of operations, each one byte: the low 4 bits pick the edit; for an insert, the byte after it
// picks a character from a set of 1- to 4-byte, wide and zero-width ones, repeated by the next
// byte's low 3 bits. Checked after every edit:
//   - the text is valid UTF-8 of whole characters, and len <= LINEEDIT_MAX;
//   - the text never starts with a zero-width character (it would join the prompt);
//   - the cursor is within the text, on a character boundary, and never just before a
//     zero-width character (inside a visible character);
//   - the kill buffer is valid UTF-8 too, and the bytes past len and kill_len are zero.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "shell/charwidth.h"
#include "shell/lineedit.h"

#include "fuzz.h"

static const char *const chars[] = {
    "a", " ", "/", ".", "-", "Z", "9",
    "\xc3\xa9",                 // é
    "\xe6\xbc\xa2",             // 漢 (wide)
    "\xcc\x81",                 // combining acute (zero width)
    "\xf0\x9f\x98\x80",         // 😀 (4 bytes, wide)
};
#define NCHARS (sizeof(chars) / sizeof(chars[0]))

// Decode the character at i (valid UTF-8 assumed after the length check); its length, or 0.
static size_t decode(const char *s, size_t n, size_t i, unsigned long *cp) {
    unsigned char c = (unsigned char)s[i];
    size_t len = c < 0x80 ? 1 : (c >= 0xc2 && c <= 0xdf) ? 2 : (c >= 0xe0 && c <= 0xef) ? 3
               : (c >= 0xf0 && c <= 0xf4) ? 4 : 0;
    if (!len || i + len > n)
        return 0;
    unsigned long v = len == 1 ? c : c & (0x7fu >> len);
    for (size_t k = 1; k < len; k++) {
        if (((unsigned char)s[i + k] & 0xc0) != 0x80)
            return 0;
        v = v << 6 | ((unsigned char)s[i + k] & 0x3f);
    }
    *cp = v;
    return len;
}

static void check_utf8(const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned long cp;
        size_t len = decode(s, n, i, &cp);
        if (!len)
            abort();
        i += len;
    }
}

static void check(const lineedit_t *le) {
    if (le->len > LINEEDIT_MAX || le->cursor > le->len || le->kill_len > LINEEDIT_MAX)
        abort();
    check_utf8(le->text, le->len);
    if (le->len) {                              // never a zero-width character first
        unsigned long first;
        decode(le->text, le->len, 0, &first);
        if (charwidth((uint32_t)first) == 0)
            abort();
    }
    check_utf8(le->kill, le->kill_len);
    bool boundary = le->cursor == le->len;
    for (size_t i = 0; i < le->len && !boundary;) {
        unsigned long cp;
        size_t len = decode(le->text, le->len, i, &cp);
        if (i == le->cursor) {
            boundary = true;
            if (le->cursor > 0 && charwidth((uint32_t)cp) == 0)
                abort();                        // inside a visible character
        }
        if (i > le->cursor)
            break;
        i += len;
    }
    if (!boundary)
        abort();
    for (size_t i = le->len; i < LINEEDIT_MAX; i++)
        if (le->text[i])
            abort();
    for (size_t i = le->kill_len; i < LINEEDIT_MAX; i++)
        if (le->kill[i])
            abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    lineedit_t le;
    memset(&le, 0, sizeof(le));
    while (size) {
        uint8_t op = fuzz_byte(&data, &size);
        switch (op & 0x0f) {
        case 0: case 1: case 2: {
            const char *c = chars[fuzz_byte(&data, &size) % NCHARS];
            unsigned reps = (fuzz_byte(&data, &size) & 7) + 1;
            for (unsigned r = 0; r < reps; r++)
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
        default:
            if (op & 0x20)
                lineedit_transpose(&le);
            else if (op & 0x10)
                lineedit_clear(&le);
            else
                lineedit_set(&le, le.kill, le.kill_len);
            break;
        }
        check(&le);
    }
    return 0;
}
