// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The bottom line of a full-screen view (see prompt.h): a text prompt, a choice, a message.

#include "edit/prompt.h"

#include <stdint.h>
#include <string.h>

#include "core/utf8cut.h"
#include "edit/screen.h"

#define CTRL(c) ((c) & 0x1f)

void prompt_init(prompt_t *p) {
    memset(p, 0, sizeof(*p));
}

void prompt_message(prompt_t *p, const char *msg) {
    utf8_copy(p->msg, sizeof(p->msg), msg);     // a long name's message: whole characters
    p->keep = false;
}

void prompt_progress(prompt_t *p, const char *msg) {
    prompt_message(p, msg);
    p->keep = msg[0] != '\0';
}

void prompt_ask(prompt_t *p, const char *label, const char *prefill, size_t cap, int also) {
    p->mode = PROMPT_TEXT;
    p->label = label;
    p->also = also;
    p->cap = cap > PROMPT_TEXT_MAX ? PROMPT_TEXT_MAX : cap;
    char from[PROMPT_TEXT_MAX + 1];         // the prefill may be p->text itself
    utf8_copy(from, p->cap + 1, prefill ? prefill : "");
    memcpy(p->text, from, sizeof(from));
    p->len = strlen(p->text);
}

void prompt_choose(prompt_t *p, const char *question, const char *keys) {
    prompt_message(p, "");
    utf8_copy(p->question, sizeof(p->question), question);
    p->mode = PROMPT_CHOICE;
    p->keys = keys;
    p->choice = 0;
}

void prompt_close(prompt_t *p) {
    p->mode = PROMPT_IDLE;
}

// Does the text end in a character still missing bytes?
static bool incomplete(const prompt_t *p) {
    size_t i = p->len, cont = 0;
    while (i && cont < 3 && utf8_continuation(p->text[i - 1]))
        i--, cont++;
    if (!i || ((unsigned char)p->text[i - 1] & 0xc0) != 0xc0)
        return false;
    return utf8_seq_len(p->text[i - 1]) > cont + 1;
}

static bool cancels(int key) {
    return key == CTRL('C') || key == CTRL('G') || key == CTRL('Q');
}

static prompt_result_t text_key(prompt_t *p, int key) {
    if (key == '\r') {
        p->mode = PROMPT_IDLE;
        return PROMPT_ENTER;
    }
    if (cancels(key) || (p->also && key == p->also)) {
        p->mode = PROMPT_IDLE;
        return PROMPT_CANCEL;
    }
    if (key == 0x7f || key == '\b') {
        while (p->len && utf8_continuation(p->text[p->len - 1]))
            p->len--;                       // a whole UTF-8 character
        if (p->len)
            p->len--;
        p->text[p->len] = '\0';
    } else if (key >= 0x20 && key <= 0xff && key != 0x7f) {
        // Whole characters only: a lead byte whose character doesn't fit is refused, and so are
        // the bytes after it (a byte of a character goes in only after its start), so a full
        // prompt never ends in a cut character (that a replacement would put in the text).
        size_t need = (key & 0xc0) == 0x80 ? (incomplete(p) ? 1 : 0) : utf8_seq_len((char)key);
        if (need && p->len + need <= p->cap) {
            p->text[p->len++] = (char)key;
            p->text[p->len] = '\0';
        }
    }
    return PROMPT_TYPING;
}

static prompt_result_t choice_key(prompt_t *p, int key) {
    if (cancels(key)) {
        p->mode = PROMPT_IDLE;
        return PROMPT_CANCEL;
    }
    int k = key >= 'A' && key <= 'Z' ? key + ('a' - 'A') : key;
    if (k > 0 && k < 0x80 && strchr(p->keys, k)) {
        p->mode = PROMPT_IDLE;
        p->choice = k;
        return PROMPT_CHOSE;
    }
    return PROMPT_TYPING;
}

prompt_result_t prompt_key(prompt_t *p, int key) {
    switch (p->mode) {
    case PROMPT_TEXT:
        return text_key(p, key);
    case PROMPT_CHOICE:
        return choice_key(p, key);
    default:
        if (!p->keep)
            p->msg[0] = '\0';
        return PROMPT_NOT_MINE;
    }
}

bool prompt_shown(const prompt_t *p) {
    return p->mode != PROMPT_IDLE || p->msg[0] != '\0';
}

// The columns a text gets at least, once it doesn't fit beside its label (half the screen on one
// narrower than twice that): the label gives them up.
#define TEXT_COLS_MIN 8

static size_t width(const char *s) {
    size_t used;
    screen_put_text(NULL, 0, s, SIZE_MAX, &used);
    return used;
}

// The end of `s` that takes at most `cols` columns, from the start of a character.
static const char *tail(const char *s, size_t cols) {
    size_t len = strlen(s);
    for (size_t w = width(s); w > cols;) {
        unit_t u = screen_unit((const unsigned char *)s, len, 0);
        w -= u.tab ? 1 : u.width;           // as screen_put_text() lays it out
        s += u.len;
        len -= u.len;
    }
    return s;
}

// What is shown of a text prompt over `cols` columns: all of it if it fits, else the end of the
// text, with the last column left for the cursor, and of the label what then has room, its end
// too (": " stays beside the text). Returns the columns both take.
static size_t text_parts(const prompt_t *p, size_t cols, const char **label, const char **text) {
    *label = p->label;
    *text = p->text;
    size_t lw = width(p->label), all = lw + width(p->text);
    if (all <= cols)
        return all;
    size_t least = cols / 2 < TEXT_COLS_MIN ? cols / 2 : TEXT_COLS_MIN;
    if (lw + least > cols) {
        *label = tail(p->label, cols - least);
        lw = width(*label);
    }
    *text = tail(p->text, cols > lw ? cols - lw - 1 : 0);
    return lw + width(*text);
}

// A choice's question. One that doesn't fit is shown up to its question mark, with its keys after
// it, since they are what the user must see: "replace? (y/n/a)". If that is still too long, it is
// cut with a mark, so that a number cut in two doesn't read as another one.
static size_t choice_row(const prompt_t *p, char *out, size_t n, size_t cols) {
    if (width(p->question) <= cols)
        return screen_put_text(out, n, p->question, cols, NULL);
    char q[PROMPT_MSG_MAX];
    memcpy(q, p->question, sizeof(q));
    char *mark = strrchr(q, '?');
    if (mark)
        mark[1] = '\0';
    size_t keys = 2 * strlen(p->keys) + 2;  // " (y/n/a)" without the last '/', and its ')'
    size_t room = cols > keys ? cols - keys : 0;
    bool cut = room && width(q) > room;
    n = screen_put_text(out, n, q, cut ? room - 1 : room, NULL);
    if (cut)
        n = screen_put(out, n, "…", strlen("…"));
    if (keys > cols)
        return screen_put_text(out, n, p->keys, cols, NULL);
    for (size_t i = 0; p->keys[i]; i++) {
        n = screen_put(out, n, i ? "/" : " (", i ? 1 : 2);
        out[n++] = p->keys[i];
    }
    out[n++] = ')';
    return n;
}

size_t prompt_row(const prompt_t *p, char *out, size_t n, size_t cols) {
    if (p->mode == PROMPT_CHOICE)
        return choice_row(p, out, n, cols);
    if (p->mode != PROMPT_TEXT)
        return screen_put_text(out, n, p->msg, cols, NULL);
    const char *label, *text;
    text_parts(p, cols, &label, &text);
    n = screen_put_text(out, n, label, cols, NULL);
    return screen_put_text(out, n, text, cols, NULL);
}

bool prompt_cursor(const prompt_t *p, size_t cols, int *col) {
    if (p->mode != PROMPT_TEXT)
        return false;
    const char *label, *text;
    size_t c = text_parts(p, cols, &label, &text) + 1;
    *col = (int)(c > cols ? cols : c);
    return true;
}
