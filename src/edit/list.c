// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A list for full-screen programs (list.h): the cursor, the scroll position, the search and the
// bottom row. The rows are the source's: asked for a row at a time, into one buffer.

#include "edit/list.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/utf8cut.h"
#include "shell/keys.h"

#define CTRL(c) ((c) & 0x1f)

static void begin_frame(void *ctx);
static size_t render_row(void *ctx, int r, char *out);
static void cursor_at(void *ctx, int *row, int *col, bool *shown);
static void scan_end(list_t *l, const char *msg);

static void changed(list_t *l) {
    screen_changed(&l->scr);
}

// Only the status row changed. The list's rows aren't asked for again: they may cost the source a
// read of the card each, and a search changes the words many times.
static void status_changed(list_t *l) {
    screen_row_changed(&l->scr, l->scr.rows - 1);
}

// Rows of the list on screen: all but the bottom row.
static size_t text_rows(const list_t *l) {
    return (size_t)(l->scr.rows - 1);
}

// The last row, or 0 on an empty list.
static size_t last(const list_t *l) {
    return l->count ? l->count - 1 : 0;
}

void list_init(list_t *l, const char *title, list_source_t src, const char *keys) {
    memset(l, 0, sizeof(*l));
    l->src = src;
    l->keys = keys ? keys : "";
    utf8_copy(l->title, sizeof(l->title), title);       // cut on a character's boundary
    prompt_init(&l->prompt);
    screen_init(&l->scr, begin_frame, render_row, cursor_at, l);
    l->count = src.count(src.ctx);
}

void list_bind(list_t *l, const int *codes) {
    l->codes = codes;
}

void list_resize(list_t *l, int rows, int cols) {
    screen_resize(&l->scr, rows, cols);
}

// The setters draw only when what is shown changes: a program may set the same words at every
// step.
void list_message(list_t *l, const char *msg) {
    char was[PROMPT_MSG_MAX];
    memcpy(was, l->prompt.msg, sizeof(was));
    prompt_message(&l->prompt, msg);
    if (strcmp(was, l->prompt.msg))
        changed(l);
}

void list_set_title(list_t *l, const char *title) {
    char now[sizeof(l->title)];
    utf8_copy(now, sizeof(now), title);
    if (strcmp(now, l->title)) {
        strcpy(l->title, now);
        changed(l);
    }
}

void list_set_status(list_t *l, const char *text) {
    char now[sizeof(l->status)];
    utf8_copy(now, sizeof(now), text ? text : "");
    if (strcmp(now, l->status)) {
        strcpy(l->status, now);
        status_changed(l);
    }
}

void list_set_empty(list_t *l, const char *text) {
    bool same = text == l->empty || (text && l->empty && !strcmp(text, l->empty));
    l->empty = text;
    if (!same)
        changed(l);
}

void list_set_log_waiting(list_t *l, int n) {
    if (n != l->log_waiting) {
        l->log_waiting = n;
        changed(l);
    }
}

size_t list_cursor(const list_t *l) {
    return l->count ? l->cursor : LIST_NO_ROW;
}

int list_last_key(const list_t *l) {
    return l->key;
}

bool list_for_tagged(const list_t *l) {
    return l->for_tagged;
}

void list_goto(list_t *l, size_t i) {
    l->cursor = i > last(l) ? last(l) : i;
    changed(l);
}

bool list_busy(const list_t *l) {
    return l->scan.on;
}

// --- the program's questions ---------------------------------------------------------------------

static bool row_free(const list_t *l) {
    return !l->scan.on && !l->finding && !l->jumping && !l->asking;
}

static void asked(list_t *l, int id) {
    l->asking = true;
    l->ask_id = id;
    l->semicolon = false;                   // a `;` waiting for its key is dropped
    changed(l);
}

bool list_ask(list_t *l, int id, const char *label, const char *prefill, size_t cap) {
    if (!row_free(l))
        return false;
    prompt_ask(&l->prompt, label, prefill, cap, 0);
    asked(l, id);
    return true;
}

bool list_choose(list_t *l, int id, const char *question, const char *keys) {
    if (!row_free(l))
        return false;
    prompt_choose(&l->prompt, question, keys);
    asked(l, id);
    return true;
}

bool list_asking(const list_t *l) {
    return l->asking;
}

bool list_typing(const list_t *l) {
    return l->finding || l->jumping;
}

bool list_has_message(const list_t *l) {
    return l->prompt.msg[0] != '\0';
}

const list_answer_t *list_answer(const list_t *l) {
    return &l->answer;
}

// A key while the program's question is open: LIST_ANSWER once it is answered or cancelled.
static list_action_t answer_key(list_t *l, int key) {
    prompt_result_t r = prompt_key(&l->prompt, key);
    if (r == PROMPT_TYPING || r == PROMPT_NOT_MINE)
        return LIST_NONE;
    l->asking = false;                      // a message that came meanwhile shows now
    l->answer = (list_answer_t){.id = l->ask_id, .cancelled = r == PROMPT_CANCEL};
    if (r == PROMPT_ENTER)
        l->answer.text = prompt_text(&l->prompt);
    else if (r == PROMPT_CHOSE)
        l->answer.choice = prompt_choice(&l->prompt);
    return LIST_ANSWER;
}

void list_redraw(list_t *l) {
    changed(l);
}

void list_changed(list_t *l, size_t cursor) {
    size_t on_screen = l->cursor >= l->top ? l->cursor - l->top : 0;
    l->count = l->src.count(l->src.ctx);
    if (cursor != LIST_KEEP)
        l->cursor = cursor;
    if (l->cursor > last(l))
        l->cursor = last(l);
    // The cursor's row stays where it was on the screen, if there are rows enough above it.
    l->top = l->cursor > on_screen ? l->cursor - on_screen : 0;
    if (l->scan.on) {
        l->scan.on = false;
        prompt_message(&l->prompt, "search stopped: the list changed");
    }
    changed(l);
}

// Rows of [a, b) that are among the n circular rows from i of a list of `count`.
static size_t overlap(size_t a, size_t b, size_t i, size_t n, size_t count) {
    size_t got = 0, end = i + n > count ? count : i + n;
    if (a < end && b > i)                               // [i, end)
        got += (b < end ? b : end) - (a > i ? a : i);
    if (i + n > count) {                                // and [0, i + n - count)
        size_t e2 = i + n - count;
        if (a < e2)
            got += (b < e2 ? b : e2) - a;
    }
    return got;
}

// The search's rows still to look at, after one splice of a list of `count` rows (list.h):
// they are the `left` rows from `i` on, round the end of the list. False if the splice
// doesn't fit.
typedef struct {
    size_t count, cursor, i, left;
    bool wrapped;                           // the search's next row went from the end
} spliced_t;

static bool splice_one(spliced_t *s, const list_splice_t *c, bool scanning) {
    size_t at = c->at, r = c->removed, a = c->added, end = at + r;
    if (at > s->count || r > s->count - at || a > SIZE_MAX - (s->count - r))
        return false;
    if (!s->count)
        s->cursor = 0;                      // an empty list's cursor has no item to follow
    else if (s->cursor >= end)
        s->cursor = s->cursor - r + a;
    else if (s->cursor >= at)
        s->cursor = at;                     // its item went: the row now at its place
    if (scanning) {
        if (r == s->count) {                // every row went: the new ones are all to look at
            s->i = 0;
            s->left = a;
        } else {
            // The new rows stand before the row after the removed ones (the first, round the
            // end): they are to look at if that row is, and it isn't the start of the rows
            // already seen. If it is the search's next row, they come next.
            size_t after = end == s->count ? 0 : end;
            bool unseen = (after + s->count - s->i) % s->count < s->left;
            size_t gone = overlap(at, end, s->i, s->left, s->count);
            if ((s->i >= at && s->i < end) || s->i == after)
                s->i = at;
            else if (s->i > at)
                s->i = s->i - r + a;
            s->left = s->left - gone + (unseen ? a : 0);
        }
    }
    s->count = s->count - r + a;
    if (scanning && s->i >= s->count) {
        s->i = 0;                           // its next row went from the end: on from the first
        s->wrapped = true;
    }
    return true;
}

void list_spliced(list_t *l, const list_splice_t *ch, size_t n) {
    spliced_t s = {.count = l->count, .cursor = l->cursor, .i = l->scan.i, .left = l->scan.left};
    bool ok = true;
    for (size_t k = 0; ok && k < n; k++)
        ok = splice_one(&s, &ch[k], l->scan.on);
    if (!ok || l->src.count(l->src.ctx) != s.count) {
        list_changed(l, LIST_KEEP);
        return;
    }
    size_t on_screen = l->cursor >= l->top ? l->cursor - l->top : 0;
    l->count = s.count;
    l->cursor = s.cursor > last(l) ? last(l) : s.cursor;
    l->top = l->cursor > on_screen ? l->cursor - on_screen : 0;
    if (l->scan.on) {
        l->scan.i = s.left ? s.i : 0;
        l->scan.left = s.left;
        l->scan.wrapped |= s.wrapped;
        if (!s.left)
            scan_end(l, "not found");       // every row it had still to look at went
    }
    changed(l);
}

// --- search --------------------------------------------------------------------------------------

static unsigned char fold_byte(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

// Does row i's text hold last_find? Leaves the row in l->text.
static bool row_matches(list_t *l, size_t i) {
    l->text[0] = '\0';
    l->src.row(l->src.ctx, i, l->text, sizeof(l->text), (size_t)l->scr.cols);
    l->text[sizeof(l->text) - 1] = '\0';
    const char *q = l->last_find;
    size_t qn = strlen(q), tn = strlen(l->text);
    for (size_t at = 0; at + qn <= tn; at++) {
        size_t k = 0;
        while (k < qn) {
            unsigned char c = (unsigned char)l->text[at + k];
            if ((l->fold ? fold_byte(c) : c) != (unsigned char)q[k])
                break;
            k++;
        }
        if (k == qn)
            return true;
    }
    return false;
}

static void scan_end(list_t *l, const char *msg) {
    l->scan.on = false;
    prompt_message(&l->prompt, msg);
    changed(l);
}

// Look at up to LIST_SCAN_ROWS more rows; the search ends on a match or when every row was seen.
// A step stops at the list's last row, so its rows are one run the source is told of first
// (window(), as before a frame): a search that wraps goes on from the first row at the next step.
static void scan_some(list_t *l) {
    size_t n = l->count - l->scan.i;
    if (n > LIST_SCAN_ROWS)
        n = LIST_SCAN_ROWS;
    if (n > l->scan.left)
        n = l->scan.left;
    if (n && l->src.window)
        l->src.window(l->src.ctx, l->scan.i, n);
    for (; n; n--) {
        size_t i = l->scan.i;
        l->scan.left--;
        if (row_matches(l, i)) {
            l->cursor = i;
            scan_end(l, l->scan.wrapped ? "search wrapped around" : "");
            return;
        }
        if (i + 1 >= l->count) {
            l->scan.i = 0;
            l->scan.wrapped = true;
        } else {
            l->scan.i = i + 1;
        }
    }
    if (!l->scan.left)
        scan_end(l, "not found");
}

// Search for last_find from the row after the cursor, round to the cursor's own.
static void find_next(list_t *l) {
    if (!l->last_find[0]) {
        list_message(l, "no search yet: / searches");
        return;
    }
    if (!l->count) {
        list_message(l, "not found");
        return;
    }
    l->fold = true;
    for (const char *c = l->last_find; *c; c++)
        if (*c >= 'A' && *c <= 'Z')
            l->fold = false;
    l->scan.on = true;
    l->scan.left = l->count;
    l->scan.wrapped = l->cursor + 1 >= l->count;
    l->scan.i = l->scan.wrapped ? 0 : l->cursor + 1;
    l->scan.timed = false;
    prompt_message(&l->prompt, "");
    changed(l);                             // the status row shows the search
    scan_some(l);
}

void list_step(list_t *l, uint64_t now_us) {
    // Not while a frame is part out (the channel took less than a frame): its other rows are
    // still to be asked for, from the window the source was told when it began.
    if (!l->scan.on || l->scr.drawing)
        return;
    if (!l->scan.timed) {
        l->scan.timed = true;
        l->scan.shown_us = now_us;
    }
    scan_some(l);
    if (l->scan.on && now_us - l->scan.shown_us >= LIST_PROGRESS_US) {
        l->scan.shown_us = now_us;
        status_changed(l);                  // the progress, not at every step
    }
}

// --- keys ----------------------------------------------------------------------------------------

static bool quits(int key) {
    return key == 'q' || key == CTRL('Q') || key == CTRL('X');
}

static bool program_key(const list_t *l, int key) {
    if (key > 0x20 && key < 0x7f && strchr(l->keys, key) != NULL)
        return true;
    for (const int *c = l->codes; c && *c; c++)
        if (*c == key)
            return true;
    return false;
}

// One of the program's keys, for the cursor's row or (after `;`) the tagged rows.
static list_action_t hand_over(list_t *l, int key, bool tagged) {
    l->key = key;
    l->for_tagged = tagged;
    return LIST_KEY;
}

// A key while the search or row-number prompt is open.
static void prompt_keys(list_t *l, int key) {
    prompt_result_t r = prompt_key(&l->prompt, key);
    if (r == PROMPT_TYPING || r == PROMPT_NOT_MINE)
        return;
    bool finding = l->finding;
    l->finding = l->jumping = false;
    if (r != PROMPT_ENTER) {
        list_message(l, "");
        return;
    }
    const char *text = prompt_text(&l->prompt);
    if (finding) {
        if (*text)                          // empty: the last search again
            snprintf(l->last_find, sizeof(l->last_find), "%s", text);
        find_next(l);
        return;
    }
    char *end;
    unsigned long n = strtoul(text, &end, 10);
    if (!*text || *end || n < 1 || n > l->count) {
        char m[64];
        if (l->count)
            snprintf(m, sizeof(m), "no such row: there are 1 to %lu", (unsigned long)l->count);
        else
            snprintf(m, sizeof(m), "no such row: the list is empty");
        list_message(l, m);
        return;
    }
    list_message(l, "");
    l->cursor = (size_t)n - 1;
}

list_action_t list_key(list_t *l, int key) {
    changed(l);
    if (l->scan.on) {                       // a search: it can be stopped, or the list left
        if (key == CTRL('C') || key == CTRL('G')) {
            l->scan.on = false;
            prompt_message(&l->prompt, "stopped");
        } else if (quits(key)) {
            l->scan.on = false;
            return LIST_QUIT;
        } else if (key == CTRL('L')) {
            screen_invalidate(&l->scr);
            return LIST_RESIZE;
        }
        return LIST_NONE;
    }
    if (l->asking)
        return answer_key(l, key);
    if (l->finding || l->jumping) {
        prompt_keys(l, key);
        return LIST_NONE;
    }
    prompt_message(&l->prompt, "");         // a message lasts until the next key
    key = keys_unshift(key);
    if (l->semicolon) {                     // `;` then one of the program's keys, or nothing
        l->semicolon = false;
        if (program_key(l, key))
            return hand_over(l, key, true);
        if (key != CTRL('C') && key != CTRL('G'))
            prompt_message(&l->prompt, "that key does nothing to tagged rows");
        return LIST_NONE;
    }
    // g and G go to the first and last row unless the program claimed them (Home and End still
    // do): a program with another use for them, reply to all, say.
    if ((key == 'g' || key == 'G') && program_key(l, key))
        return hand_over(l, key, false);
    size_t page = text_rows(l), max_top = l->count > page ? l->count - page : 0;
    switch (key) {
    case 'j':
    case KEY_DOWN:
        if (l->cursor < last(l))
            l->cursor++;
        break;
    case 'k':
    case KEY_UP:
        if (l->cursor > 0)
            l->cursor--;
        break;
    case ' ':
    case KEY_PGDN:
        l->top = l->top + page > max_top ? max_top : l->top + page;
        l->cursor = l->cursor + page > last(l) ? last(l) : l->cursor + page;
        break;
    case 'b':
    case KEY_PGUP:
        l->top = l->top > page ? l->top - page : 0;
        l->cursor = l->cursor > page ? l->cursor - page : 0;
        break;
    case 'g':
    case KEY_HOME:
    case KEY_CTRL_HOME:
        l->cursor = 0;
        break;
    case 'G':
    case KEY_END:
    case KEY_CTRL_END:
        l->cursor = last(l);
        break;
    case '/':
    case CTRL('F'):
    case CTRL('W'):
        l->finding = true;
        prompt_ask(&l->prompt, "Search: ", NULL, LIST_FIND_MAX, CTRL('F'));
        break;
    case 'n':
        find_next(l);
        break;
    case ';':
        if (*l->keys || (l->codes && *l->codes)) {
            l->semicolon = true;
            prompt_message(&l->prompt, "; then a key: for the tagged rows");
        }
        break;
    case '\r':
        if (l->count)
            return LIST_OPEN;
        break;
    case CTRL('L'):
        screen_invalidate(&l->scr);
        return LIST_RESIZE;
    default:
        if (quits(key))
            return LIST_QUIT;
        if (key >= '0' && key <= '9') {     // a row number: the digit starts it
            char digit[2] = {(char)key, '\0'};
            l->jumping = true;
            prompt_ask(&l->prompt, "Row: ", digit, 9, 0);
        } else if (program_key(l, key)) {
            return hand_over(l, key, false);
        }
        break;
    }
    return LIST_NONE;
}

// --- drawing -------------------------------------------------------------------------------------

size_t list_cell(char *out, size_t cap, size_t n, const char *text, size_t width) {
    size_t len = strlen(text), col = 0;
    if (!cap)
        return n;
    for (size_t p = 0; p < len;) {
        unit_t u = screen_unit((const unsigned char *)text + p, len - p, col);
        size_t w = u.tab ? 1 : u.width, bytes = u.glyph && !u.tab ? u.len : 1;
        if (col + w > width || n + bytes >= cap)
            break;
        if (u.tab)
            out[n++] = ' ';
        else if (!u.glyph)
            out[n++] = '?';
        else {
            memcpy(out + n, text + p, u.len);
            n += u.len;
        }
        col += w;
        p += u.len;
    }
    for (; col < width && n + 1 < cap; col++)
        out[n++] = ' ';
    out[n < cap ? n : cap - 1] = '\0';
    return n;
}

// Put the view right before a frame: the cursor's row on screen, no rows past the end shown
// while there are rows above to show, and the source told which rows are coming.
static void begin_frame(void *ctx) {
    list_t *l = ctx;
    size_t page = text_rows(l);
    if (l->cursor > last(l))
        l->cursor = last(l);
    if (l->cursor < l->top)
        l->top = l->cursor;
    if (l->cursor >= l->top + page)
        l->top = l->cursor - page + 1;
    size_t max_top = l->count > page ? l->count - page : 0;
    if (l->top > max_top)
        l->top = max_top;
    if (l->src.window && l->count) {
        size_t n = l->count - l->top < page ? l->count - l->top : page;
        l->src.window(l->src.ctx, l->top, n);
    }
}

static size_t status_row(list_t *l, char *out, size_t n) {
    size_t cols = (size_t)l->scr.cols;
    if (l->scan.on) {
        char line[96];
        snprintf(line, sizeof(line), "searching: %lu of %lu rows (%s stops)",
                 (unsigned long)(l->count - l->scan.left), (unsigned long)l->count, prompt_stop_key());
        return screen_put_text(out, n, line, cols, NULL);
    }
    if (prompt_shown(&l->prompt))           // a prompt, or a message
        return prompt_row(&l->prompt, out, n, cols);
    // Left to right: the title, the program's words (and the held log count), the position.
    // The position is kept whole on a narrow screen, then the words, then the title.
    char left[sizeof(l->title) + 2], words[sizeof(l->status) + 64], pos[48];
    snprintf(left, sizeof(left), " %s", l->title);
    int w = 0;
    words[0] = '\0';
    if (l->log_waiting)
        w = snprintf(words, sizeof(words), "%d log message%s held (dmesg) | ", l->log_waiting,
                     l->log_waiting == 1 ? "" : "s");
    if (l->status[0])
        snprintf(words + w, sizeof(words) - (size_t)w, "%s | ", l->status);
    if (l->count)
        snprintf(pos, sizeof(pos), "%lu/%lu ", (unsigned long)l->cursor + 1,
                 (unsigned long)l->count);
    else
        snprintf(pos, sizeof(pos), "empty ");
    size_t pused, wall, wused, used;
    screen_put_text(NULL, 0, pos, cols, &pused);
    screen_put_text(NULL, 0, words, sizeof(words), &wall);
    size_t avail = cols - pused, gap = 0;
    if (wall <= avail) {
        wused = wall;
    } else {                                // cut: a space keeps it apart from the position
        gap = avail ? 1 : 0;
        screen_put_text(NULL, 0, words, avail - gap, &wused);
        gap = avail - wused;                // (more than one if a wide character didn't fit)
    }
    size_t room = avail - wused - gap;
    n = screen_put(out, n, "\x1b[7m", 4);
    n = screen_put_text(out, n, left, room, &used);
    for (; used < room; used++)
        out[n++] = ' ';
    n = screen_put_text(out, n, words, wused, NULL);
    for (; gap; gap--)
        out[n++] = ' ';
    n = screen_put_text(out, n, pos, pused, NULL);
    return screen_put(out, n, "\x1b[m", 3);
}

static size_t render_row(void *ctx, int r, char *out) {
    list_t *l = ctx;
    size_t n = screen_row_start(r, out), cols = (size_t)l->scr.cols;
    if ((size_t)r >= text_rows(l))
        return status_row(l, out, n);
    size_t i = l->top + (size_t)r;
    if (i >= l->count) {
        if (!l->count && r == 0 && l->empty)
            n = screen_put_text(out, n, l->empty, cols, NULL);
        return n;
    }
    l->text[0] = '\0';
    l->src.row(l->src.ctx, i, l->text, sizeof(l->text), cols);
    l->text[sizeof(l->text) - 1] = '\0';
    unsigned attr = l->src.attr ? l->src.attr(l->src.ctx, i) : 0;
    bool cursor = i == l->cursor;
    // One switch of attributes before the row and one off after it (screen.h's budget).
    char sgr[16];
    int s = 0;
    if (attr & LIST_BOLD)
        s += snprintf(sgr + s, sizeof(sgr) - (size_t)s, ";1");
    if (attr & LIST_DIM)
        s += snprintf(sgr + s, sizeof(sgr) - (size_t)s, ";2");
    if (attr & LIST_UNDERLINE)
        s += snprintf(sgr + s, sizeof(sgr) - (size_t)s, ";4");
    if (cursor)
        s += snprintf(sgr + s, sizeof(sgr) - (size_t)s, ";7");
    if (s) {
        n = screen_put(out, n, "\x1b[", 2);
        n = screen_put(out, n, sgr + 1, (size_t)s - 1);
        out[n++] = 'm';
    }
    size_t used;
    n = screen_put_text(out, n, l->text, cols, &used);
    if (cursor)                             // the bar spans the row
        for (; used < cols; used++)
            out[n++] = ' ';
    if (s)
        n = screen_put(out, n, "\x1b[m", 3);
    return n;
}

static void cursor_at(void *ctx, int *row, int *col, bool *shown) {
    list_t *l = ctx;
    *row = l->scr.rows;
    *col = 1;
    *shown = prompt_cursor(&l->prompt, (size_t)l->scr.cols, col);
}
