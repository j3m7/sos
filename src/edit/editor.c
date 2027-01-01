// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full-screen editor's model and screen (see editor.h). Depends only on screen.c, keys.h
// and the C library, so it builds on the host for unit tests.
//
// Text is bytes in a gap buffer. A character takes the columns screen_unit() says (screen.h):
// two for wide CJK characters and most emoji, none for combining marks (an accent added to the
// letter before it), one otherwise; a tab goes up to the next multiple of EDITOR_TAB. The cursor
// moves by character, and a character with the combining marks after it (up to EDITOR_MAX_MARKS)
// moves and deletes as one; a mark beyond that, or with no character to go on, shows as '?', as
// does anything a terminal could act on or that would hide what the bytes are.
// Lines don't wrap: the view scrolls sideways to follow the cursor.

#include "edit/editor.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/utf8cut.h"
#include "shell/keys.h"

#define CTRL(c) ((c) & 0x1f)

// Text may be a secret (a /var/conf file opened on the console): wiped before its memory goes
// back, as the shell wipes secrets. volatile, so the compiler keeps a store nothing reads after.
static void wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
}

// Text walked along (columns, and bytes scanned for a line's ends, a word or a match) by the key
// being handled (editor_key() adds them up).
static size_t walk;

// --- gap buffer ----------------------------------------------------------------------------------

size_t editor_len(const editor_t *ed) {
    return ed->cap - (ed->gap_end - ed->gap);
}

char editor_at(const editor_t *ed, size_t i) {
    return i < ed->gap ? ed->buf[i] : ed->buf[i + (ed->gap_end - ed->gap)];
}

static unsigned char at(const editor_t *ed, size_t i) {
    return (unsigned char)editor_at(ed, i);
}

static void move_gap(editor_t *ed, size_t pos) {
    if (pos < ed->gap) {
        size_t n = ed->gap - pos;
        memmove(ed->buf + ed->gap_end - n, ed->buf + pos, n);
        ed->gap = pos;
        ed->gap_end -= n;
    } else if (pos > ed->gap) {
        size_t n = pos - ed->gap;
        memmove(ed->buf + ed->gap, ed->buf + ed->gap_end, n);
        ed->gap += n;
        ed->gap_end += n;
    }
}

// Room for n more bytes. The buffer is allocated at its limit when the editor opens, so it never
// grows: a realloc would hold the old and the new block at once, twice the text, when the limit
// (what the heap could spare, see edit.c) was set for one copy.
// The limit is on the text as saved, so that a file saved here opens here again: a CRLF file's
// line ends take two bytes there, one in the buffer. How many more bytes fit:
static size_t room(const editor_t *ed) {
    size_t used = editor_len(ed) + (ed->crlf ? ed->newlines : 0);
    return used < ed->limit ? ed->limit - used : 0;
}

static size_t newlines_in(const char *s, size_t n) {
    size_t found = 0;
    while (n--)
        found += *s++ == '\n';
    return found;
}

// Whether n more bytes, `lines` of them newlines, fit.
static bool reserve(const editor_t *ed, size_t n, size_t lines) {
    return n + (ed->crlf ? lines : 0) <= room(ed);
}

// The limit in words: whole KB once rounding down loses under a tenth, else bytes.
static const char *limit_words(const editor_t *ed, char *buf, size_t cap) {
    if (ed->limit >= 10 * 1024)
        snprintf(buf, cap, "%zu KB", ed->limit / 1024);
    else
        snprintf(buf, cap, "%zu bytes", ed->limit);
    return buf;
}

static bool insert(editor_t *ed, const char *s, size_t n) {
    size_t lines = newlines_in(s, n);
    if (!reserve(ed, n, lines)) {
        char m[80], l[24];
        snprintf(m, sizeof(m), "the text can't grow past %s", limit_words(ed, l, sizeof(l)));
        editor_message(ed, m);
        return false;
    }
    move_gap(ed, ed->cursor);
    memcpy(ed->buf + ed->gap, s, n);
    ed->gap += n;
    ed->cursor += n;
    ed->newlines += lines;
    ed->modified = true;
    return true;
}

static void delete(editor_t *ed, size_t pos, size_t n) {
    move_gap(ed, pos);
    ed->newlines -= newlines_in(ed->buf + ed->gap_end, n);
    ed->gap_end += n;
    ed->modified = true;
}

// --- characters and lines ------------------------------------------------------------------------

// The unit starting at pos (not a '\n'), at column col.
static size_t unit_bytes_at(const editor_t *ed, size_t pos, unsigned char s[SCREEN_UNIT_MAX]) {
    size_t avail = editor_len(ed) - pos;
    if (avail > SCREEN_UNIT_MAX)
        avail = SCREEN_UNIT_MAX;
    for (size_t i = 0; i < avail; i++)
        s[i] = at(ed, pos + i);
    return avail;
}

static unit_t unit_at(const editor_t *ed, size_t pos, size_t col) {
    unsigned char s[SCREEN_UNIT_MAX];
    return screen_unit(s, unit_bytes_at(ed, pos, s), col);
}

// Past the unit at pos (a character and its marks), or past the '\n' there.
static size_t next_pos(const editor_t *ed, size_t pos) {
    if (pos >= editor_len(ed))
        return pos;
    if (at(ed, pos) == '\n')
        return pos + 1;
    return pos + unit_at(ed, pos, 0).len;   // a unit's length doesn't depend on its column
}

static size_t line_start(const editor_t *ed, size_t pos);

// The start of the unit before pos: the '\n' before a line, or found by walking the line from
// its start (a mark's unit depends on what's before it).
static size_t prev_pos(const editor_t *ed, size_t pos) {
    if (pos == 0)
        return 0;
    if (at(ed, pos - 1) == '\n')
        return pos - 1;
    size_t p = line_start(ed, pos), last = p;
    while (p < pos) {
        last = p;
        p = next_pos(ed, p);
        walk++;
    }
    return last;
}

static size_t line_start(const editor_t *ed, size_t pos) {
    size_t from = pos;
    while (pos > 0 && at(ed, pos - 1) != '\n')
        pos--;
    walk += from - pos;
    return pos;
}

static size_t line_end(const editor_t *ed, size_t pos) {
    size_t len = editor_len(ed), from = pos;
    while (pos < len && at(ed, pos) != '\n')
        pos++;
    walk += pos - from;
    return pos;
}

static size_t col_of(const editor_t *ed, size_t pos) {
    size_t col = 0;
    for (size_t p = line_start(ed, pos); p < pos;) {
        unit_t u = unit_at(ed, p, col);
        col += u.width;
        p += u.len;
        walk++;
    }
    return col;
}

// The position on the line starting at `start` closest to column `want` (not past it).
static size_t pos_at_col(const editor_t *ed, size_t start, size_t want) {
    size_t len = editor_len(ed), col = 0, p = start;
    while (p < len && at(ed, p) != '\n') {
        unit_t u = unit_at(ed, p, col);
        if (col + u.width > want)
            break;
        col += u.width;
        p += u.len;
        walk++;
    }
    return p;
}

// Newlines in [from, to). The status bar counts over the whole text every frame, so this runs
// memchr over each half of the gap buffer rather than looking at bytes one at a time.
static size_t count_lines(const editor_t *ed, size_t from, size_t to) {
    size_t n = 0;
    while (from < to) {
        bool before = from < ed->gap;
        size_t end = before && to > ed->gap ? ed->gap : to;
        const char *p = ed->buf + (before ? from : from + (ed->gap_end - ed->gap));
        const char *stop = p + (end - from);
        for (const char *q; (q = memchr(p, '\n', (size_t)(stop - p))) != NULL; p = q + 1)
            n++;
        from = end;
    }
    return n;
}

static int text_rows(const editor_t *ed) {
    return ed->scr.rows - 2;
}

// --- setup ---------------------------------------------------------------------------------------

static void begin_frame(void *ctx);
static size_t render_row(void *ctx, int r, char *out);
static void cursor_at(void *ctx, int *row, int *col, bool *shown);

static void changed(editor_t *ed) {
    screen_changed(&ed->scr);
}

void editor_message(editor_t *ed, const char *msg) {
    prompt_message(&ed->prompt, msg);
    changed(ed);
}

void editor_invalidate(editor_t *ed) {
    screen_invalidate(&ed->scr);
}

char *editor_open(editor_t *ed, const char *name, size_t len, size_t limit, bool bulk) {
    memset(ed, 0, sizeof(*ed));
    size_t nl = strlen(name);               // a long path: its end, where the file name is
    if (nl < sizeof(ed->name))
        snprintf(ed->name, sizeof(ed->name), "%s", name);
    else
        snprintf(ed->name, sizeof(ed->name), "...%s",     // from a character's start (#886)
                 name + utf8_tail(name, nl, sizeof(ed->name) - 4));
    screen_init(&ed->scr, begin_frame, render_row, cursor_at, ed);
    size_t most = editor_max_text();        // `mem limit edit` in a test build, at each open
    ed->limit = limit > most ? most : limit;
    if (len > ed->limit)
        return NULL;
    size_t cap = ed->limit;                 // all of it at once: see reserve()
    // The pool when the caller allows it and the board has one (psram.md §3.3, §5; #1167): the
    // card layer sends a pool buffer through SRAM, so fs_read() may fill it (edit.c). Else SRAM,
    // with no reserve kept, as before: the caller sized `limit` with it (fsedit.c).
    bool pool = bulk && heap_pool_ready(HEAP_POOL_PSRAM);
    ed->buf = heap_alloc_in(HEAP_EDIT, pool ? HEAP_BULK : HEAP_INTERNAL, cap ? cap : 1);
    if (!ed->buf)
        return NULL;
    ed->cap = cap;
    ed->gap = len;                          // the caller's bytes, until editor_opened()
    ed->gap_end = cap;
    return ed->buf;
}

void editor_opened(editor_t *ed) {
    // CRLF file: every LF has a CR before it (and there's at least one). Then the CRs go, in
    // place, and come back when saving.
    char *t = ed->buf;
    size_t len = ed->gap, lf = 0, crlf = 0;
    for (size_t i = 0; i < len; i++)
        if (t[i] == '\n') {
            lf++;
            crlf += i > 0 && t[i - 1] == '\r';
        }
    ed->crlf = lf > 0 && crlf == lf;
    ed->newlines = lf;
    if (ed->crlf) {
        size_t o = 0;
        for (size_t i = 0; i < len; i++)
            if (!(t[i] == '\r' && i + 1 < len && t[i + 1] == '\n'))
                t[o++] = t[i];
        ed->gap = o;
    }
    prompt_message(&ed->prompt,
                   "Ctrl-S save, Ctrl-Q quit, Ctrl-F find, Ctrl-R replace, Ctrl-L redraw");
    editor_invalidate(ed);
}

bool editor_init(editor_t *ed, const char *name, const char *text, size_t len) {
    char *fill = editor_open(ed, name, len, editor_max_text(), false);
    if (!fill)
        return false;
    memcpy(fill, text, len);
    editor_opened(ed);
    return true;
}

void editor_free(editor_t *ed) {
    if (ed->buf)
        wipe(ed->buf, ed->cap);             // the text and the gap: all of the block
    heap_release(HEAP_EDIT, ed->buf);
    if (ed->clip)
        wipe(ed->clip, ed->clip_cap);
    heap_release(HEAP_EDIT, ed->clip);
    ed->clip = NULL;
    ed->clip_len = ed->clip_cap = 0;
    ed->buf = NULL;
    ed->cap = ed->gap = ed->gap_end = 0;
}

void editor_resize(editor_t *ed, int rows, int cols) {
    screen_resize(&ed->scr, rows, cols);
}

void editor_saved(editor_t *ed, bool ok, const char *msg) {
    if (ok)
        ed->modified = false;
    editor_message(ed, msg);
}

void editor_goto(editor_t *ed, size_t at) {
    size_t n = editor_len(ed);
    if (at > n)
        at = n;
    while (at > 0 && at < n && utf8_continuation(editor_at(ed, at)))
        at--;
    ed->cursor = at;
    changed(ed);
}

void editor_set_log_waiting(editor_t *ed, int n) {
    if (n != ed->log_waiting) {
        ed->log_waiting = n;
        changed(ed);
    }
}

// --- saving --------------------------------------------------------------------------------------

size_t editor_saved_len(const editor_t *ed) {
    size_t len = editor_len(ed);
    return len + (ed->crlf ? count_lines(ed, 0, len) : 0);
}

size_t editor_export(const editor_t *ed, size_t *pos, char *out, size_t cap) {
    size_t len = editor_len(ed), n = 0;
    while (*pos < len && n < cap) {
        char c = editor_at(ed, *pos);
        if (c == '\n' && ed->crlf) {
            if (n + 2 > cap)
                break;
            out[n++] = '\r';
        }
        out[n++] = c;
        (*pos)++;
    }
    return n;
}

// --- selection, clipboard, undo (#748, #749) ------------------------------------------------------

static void sel_clear(editor_t *ed) {
    ed->selecting = ed->shift_sel = false;
}

// The selected bytes [*from, *to), if any.
static bool sel_range(const editor_t *ed, size_t *from, size_t *to) {
    if (!ed->selecting || ed->mark == ed->cursor)
        return false;
    *from = ed->mark < ed->cursor ? ed->mark : ed->cursor;
    *to = ed->mark < ed->cursor ? ed->cursor : ed->mark;
    return true;
}

static void copy_out(const editor_t *ed, size_t from, size_t n, char *dst) {
    for (size_t i = 0; i < n; i++)
        dst[i] = editor_at(ed, from + i);
}

// "1234 bytes", or "12.3 KB" from 10 KB on.
static const char *size_words(size_t n, char *buf, size_t cap) {
    if (n < 10 * 1024)
        snprintf(buf, cap, "%zu byte%s", n, n == 1 ? "" : "s");
    else
        snprintf(buf, cap, "%zu.%zu KB", n / 1024, n % 1024 * 10 / 1024);
    return buf;
}

// The clipboard becomes [from, from + n) of the text. False, after saying why, if it's over
// EDITOR_CLIP_MAX or memory is short: the clipboard is then as it was.
static bool clip_set(editor_t *ed, size_t from, size_t n) {
    char w[24];
    if (n > EDITOR_CLIP_MAX) {
        char m[96];
        snprintf(m, sizeof(m), "selection too large to copy (%s; %d KB at most)",
                 size_words(n, w, sizeof(w)), EDITOR_CLIP_MAX / 1024);
        editor_message(ed, m);
        return false;
    }
    // No realloc: it may move the old block or give part of it back without wiping it. A copy
    // that fits reuses the block, wiped first; a bigger one takes a new block (the old one is
    // kept if that fails), and the old is wiped and freed after.
    if (ed->clip && n <= ed->clip_cap) {
        wipe(ed->clip, ed->clip_cap);
        copy_out(ed, from, n, ed->clip);
    } else {
        // Internal (docs/design/psram.md §3.3): it is wiped before it is freed, as the text may
        // be a secret. Leaves HEAP_RESERVE.
        char *b = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_INTERNAL, n ? n : 1);
        if (!b) {
            editor_message(ed, "not enough free memory to copy that (closing an SSH session "
                               "may help)");
            return false;
        }
        copy_out(ed, from, n, b);
        if (ed->clip)
            wipe(ed->clip, ed->clip_cap);
        heap_release(HEAP_EDIT, ed->clip);
        ed->clip = b;
        ed->clip_cap = n ? n : 1;
    }
    ed->clip_len = n;
    if (ed->undo_kind != EDITOR_UNDO_DELETE)    // a cut's text, or a paste's, was the old one
        ed->undo_kind = EDITOR_UNDO_NONE;
    return true;
}

static void copy(editor_t *ed) {
    size_t from, to;
    char w[24], m[64];
    if (!sel_range(ed, &from, &to)) {
        editor_message(ed, "Ctrl-Q quits, Ctrl-S saves (select with Shift+arrows or Ctrl-^ "
                           "to copy)");
        return;
    }
    if (!clip_set(ed, from, to - from))
        return;
    sel_clear(ed);
    snprintf(m, sizeof(m), "copied %s", size_words(to - from, w, sizeof(w)));
    editor_message(ed, m);
}

// Take [from, to) out, for Ctrl-Z to put back: `kind` is EDITOR_UNDO_CUT or _DELETE.
static void take_out(editor_t *ed, unsigned char kind, size_t from, size_t to, bool at_end) {
    delete(ed, from, to - from);
    ed->cursor = from;
    sel_clear(ed);
    ed->undo_kind = kind;
    ed->undo_done = false;
    ed->undo_cursor_end = at_end;
    ed->undo_pos = from;
    ed->undo_len = to - from;
}

// Backspace, Delete or Ctrl-D: the selection goes, the clipboard stays. False if there is none.
static bool delete_selection(editor_t *ed) {
    size_t from, to;
    char w[24], m[64];
    if (!sel_range(ed, &from, &to))
        return false;
    take_out(ed, EDITOR_UNDO_DELETE, from, to, ed->cursor > ed->mark);
    snprintf(m, sizeof(m), "deleted %s (Ctrl-Z undoes)", size_words(to - from, w, sizeof(w)));
    editor_message(ed, m);
    return true;
}

// Ctrl-K: the selection, or else the line the cursor is on (with its newline).
static void cut(editor_t *ed) {
    size_t from, to, len = editor_len(ed);
    bool at_end = ed->cursor >= ed->mark;
    if (!sel_range(ed, &from, &to)) {
        from = line_start(ed, ed->cursor);
        to = line_end(ed, ed->cursor);
        if (to < len)
            to++;
        at_end = true;
    }
    if (from == to) {
        editor_message(ed, "nothing to cut");
        return;
    }
    if (!clip_set(ed, from, to - from))
        return;
    take_out(ed, EDITOR_UNDO_CUT, from, to, at_end);
    char w[24], m[64];
    snprintf(m, sizeof(m), "cut %s (Ctrl-U pastes, Ctrl-Z undoes)", size_words(to - from, w, sizeof(w)));
    editor_message(ed, m);
}

static void paste(editor_t *ed) {
    if (!ed->clip_len) {
        editor_message(ed, "nothing to paste (Ctrl-K cuts, Ctrl-C copies a selection)");
        return;
    }
    sel_clear(ed);
    size_t pos = ed->cursor;
    if (!insert(ed, ed->clip, ed->clip_len))    // refused whole, said why
        return;
    ed->undo_kind = EDITOR_UNDO_PASTE;
    ed->undo_done = false;
    ed->undo_pos = pos;
    ed->undo_len = ed->clip_len;
    char w[24], m[64];
    snprintf(m, sizeof(m), "pasted %s", size_words(ed->clip_len, w, sizeof(w)));
    editor_message(ed, m);
}

// The text taken out is back: selected, as it was.
static void put_selection_back(editor_t *ed) {
    size_t pos = ed->undo_pos, end = pos + ed->undo_len;
    ed->selecting = true;
    ed->shift_sel = false;
    ed->mark = ed->undo_cursor_end ? pos : end;
    ed->cursor = ed->undo_cursor_end ? end : pos;
}

// Ctrl-Z on a replacement (#959): swap undo_new back for undo_old, or again the other way.
static void undo_replace(editor_t *ed) {
    const char *was = ed->undo_done ? ed->undo_old : ed->undo_new;   // there now
    const char *put = ed->undo_done ? ed->undo_new : ed->undo_old;
    size_t wn = strlen(was), pn = strlen(put), pos = ed->undo_pos;
    sel_clear(ed);
    if (pn > wn && !reserve(ed, pn - wn, 0)) {   // what Ctrl-R asks for has no newline
        char w[24], l[24], m[96];
        snprintf(m, sizeof(m), "can't %s: %s more doesn't fit the editor's %s",
                 ed->undo_done ? "replace again" : "undo the replacement",
                 size_words(pn - wn, w, sizeof(w)), limit_words(ed, l, sizeof(l)));
        editor_message(ed, m);
        return;
    }
    delete(ed, pos, wn);
    ed->cursor = pos;
    insert(ed, put, pn);
    ed->undo_len = pn;
    ed->undo_done = !ed->undo_done;
    editor_message(ed, ed->undo_done ? "undid the replacement (Ctrl-Z redoes it)"
                                     : "replaced again");
}

// Ctrl-Z on a deleted selection. Its bytes are still where delete() left them, last in the gap: only
// an insertion or a move of the gap writes there, and both are edits, which clear the record. So
// it needs no memory, and the text that comes back always fits.
static void undo_delete(editor_t *ed) {
    size_t pos = ed->undo_pos, n = ed->undo_len;
    if (ed->undo_done) {
        take_out(ed, EDITOR_UNDO_DELETE, pos, pos + n, ed->undo_cursor_end);
        editor_message(ed, "deleted again");
        return;
    }
    ed->gap_end -= n;
    ed->newlines += newlines_in(ed->buf + ed->gap_end, n);
    ed->modified = true;
    put_selection_back(ed);
    ed->undo_done = true;
    editor_message(ed, "undid the deletion (Ctrl-Z redoes it)");
}

// Ctrl-Z: undo the last cut or paste, or redo it once undone. The text at the record's place is
// the clipboard's (or was taken out), since any other edit, and any copy, clears the record.
static void undo(editor_t *ed) {
    if (ed->undo_kind == EDITOR_UNDO_NONE) {
        editor_message(ed, "nothing to undo (only the last cut, paste, replacement or deleted selection)");
        return;
    }
    if (ed->undo_kind == EDITOR_UNDO_DELETE) {
        undo_delete(ed);
        return;
    }
    if (ed->undo_kind == EDITOR_UNDO_REPLACE) {
        undo_replace(ed);
        return;
    }
    bool cut_rec = ed->undo_kind == EDITOR_UNDO_CUT;
    bool put_back = cut_rec != ed->undo_done;   // undo a cut, or redo a paste
    size_t pos = ed->undo_pos, n = ed->undo_len;
    sel_clear(ed);
    if (put_back) {
        if (!reserve(ed, n, newlines_in(ed->clip, ed->clip_len))) {   // the record's text
            char w[24], m[96];
            snprintf(m, sizeof(m), "can't %s: %s more doesn't fit the editor's %zu KB",
                     cut_rec ? "undo the cut" : "paste again", size_words(n, w, sizeof(w)),
                     ed->limit / 1024);
            editor_message(ed, m);
            return;
        }
        ed->cursor = pos;
        insert(ed, ed->clip, n);
        if (cut_rec)
            put_selection_back(ed);
    } else {
        delete(ed, pos, n);
        ed->cursor = pos;
    }
    ed->undo_done = !ed->undo_done;
    editor_message(ed, cut_rec ? (ed->undo_done ? "undid the cut (Ctrl-Z redoes it)" : "cut again")
                               : (ed->undo_done ? "undid the paste (Ctrl-Z redoes it)"
                                                : "pasted again"));
}

// The keys that move the cursor (a selection extends with them).
static bool movement(int key) {
    switch (key) {
    case KEY_LEFT: case KEY_RIGHT: case KEY_UP: case KEY_DOWN: case KEY_PGUP: case KEY_PGDN:
    case KEY_HOME: case KEY_END: case KEY_WORD_LEFT: case KEY_WORD_RIGHT: case KEY_CTRL_HOME:
    case KEY_CTRL_END: case CTRL('A'): case CTRL('E'):
        return true;
    }
    return false;
}

// --- keys ----------------------------------------------------------------------------------------

// The column Up and Down aim for is the cursor's after the last key that wasn't one of them. It is
// found when one of them needs it: finding it walks the line, too much to do for every key typed.
static void want_now(editor_t *ed) {
    if (ed->want_stale) {
        ed->want_col = col_of(ed, ed->cursor);
        ed->want_stale = false;
    }
}

static void line_up(editor_t *ed) {
    size_t s = line_start(ed, ed->cursor);
    if (s > 0)
        ed->cursor = pos_at_col(ed, line_start(ed, s - 1), ed->want_col);
}

static void line_down(editor_t *ed) {
    size_t e = line_end(ed, ed->cursor);
    if (e < editor_len(ed))
        ed->cursor = pos_at_col(ed, e + 1, ed->want_col);
}

// A word is letters, digits, '_' and anything non-ASCII (so every byte of a UTF-8 character,
// marks included, and the move stays on character boundaries); the rest, newlines included,
// separates words. Right goes to the end of the next word, left to the start of the previous
// one, as in Emacs and readline.
static bool word_byte(unsigned char c) {
    return c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '_';
}

static void word_right(editor_t *ed) {
    size_t len = editor_len(ed), p = ed->cursor;
    while (p < len && !word_byte(at(ed, p)))
        p++;
    while (p < len && word_byte(at(ed, p)))
        p++;
    walk += p - ed->cursor;
    ed->cursor = p;
}

static void word_left(editor_t *ed) {
    size_t p = ed->cursor;
    while (p > 0 && !word_byte(at(ed, p - 1)))
        p--;
    while (p > 0 && word_byte(at(ed, p - 1)))
        p--;
    walk += ed->cursor - p;
    ed->cursor = p;
}

static void find_next(editor_t *ed) {
    const char *q = ed->prompt.len ? ed->prompt.text : ed->last_find;
    size_t qn = strlen(q), len = editor_len(ed);
    if (!qn) {
        editor_message(ed, "");
        return;
    }
    if (q != ed->last_find)
        memcpy(ed->last_find, q, qn + 1);
    // From just after the cursor, wrapping around to the start.
    size_t start = next_pos(ed, ed->cursor);
    for (size_t k = 0; k < len; k++) {
        size_t p = (start + k) % len, i = 0;
        while (i < qn && p + i < len && at(ed, p + i) == (unsigned char)ed->last_find[i])
            i++;
        walk += i + 1;
        if (i == qn) {
            ed->cursor = p;
            ed->want_stale = true;
            editor_message(ed, p < start ? "search wrapped around" : "");
            return;
        }
    }
    editor_message(ed, "not found");
}

static editor_action_t find_key(editor_t *ed, int key) {
    prompt_result_t p = prompt_key(&ed->prompt, key);
    if (p == PROMPT_ENTER) {
        ed->finding = false;
        find_next(ed);
    } else if (p == PROMPT_CANCEL) {
        ed->finding = false;
        editor_message(ed, "");
    }
    return EDITOR_NONE;
}

// --- find and replace (#959) ---------------------------------------------------------------------

static void ask_replace(editor_t *ed) {
    char q[64];
    snprintf(q, sizeof(q), "replace? Y yes, N no, A all, %s stop", prompt_stop_key());
    prompt_choose(&ed->prompt, q, "yna");
}

static bool match_at(const editor_t *ed, size_t p, const char *q, size_t qn) {
    size_t i = 0;
    while (i < qn && at(ed, p + i) == (unsigned char)q[i])
        i++;
    walk += i + 1;
    return i == qn;
}

// The next match of last_find from *from: up to the end, then (once, *wrapped set) from the
// start, ending before `stop`. False when none is left.
static bool rep_next(const editor_t *ed, size_t *from, bool *wrapped, size_t stop, size_t *at_) {
    size_t qn = strlen(ed->last_find), len = editor_len(ed);
    for (;;) {
        size_t end = *wrapped ? stop : len;
        for (size_t p = *from; p + qn <= end; p++)
            if (match_at(ed, p, ed->last_find, qn)) {
                *at_ = p;
                return true;
            }
        if (*wrapped)
            return false;
        *wrapped = true;
        *from = 0;
    }
}

// Leave the replace: what it did, the cursor after the last replacement (or where it started).
static void rep_finish(editor_t *ed, const char *why) {
    sel_clear(ed);
    ed->replacing = EDITOR_REP_NONE;
    ed->cursor = ed->rep_done ? ed->rep_last : ed->rep_start_cursor;
    ed->want_stale = true;
    char counts[48], m[PROMPT_MSG_MAX + 56];    // why, " (", counts, ")": whole
    if (!ed->rep_skipped)
        snprintf(counts, sizeof(counts), "replaced %u", ed->rep_done);
    else
        snprintf(counts, sizeof(counts), "replaced %u, skipped %u", ed->rep_done,
                 ed->rep_skipped);
    if (why && (ed->rep_done || ed->rep_skipped))   // a reason, and what was done before it
        snprintf(m, sizeof(m), "%s (%s)", why, counts);
    else if (why)
        snprintf(m, sizeof(m), "%s", why);
    else if (!ed->rep_done && !ed->rep_skipped)
        snprintf(m, sizeof(m), "not found");
    else
        snprintf(m, sizeof(m), "%s", counts);
    editor_message(ed, m);
}

// On to the next match: highlighted (the selection, cursor at its end), and the question.
static void rep_advance(editor_t *ed) {
    size_t p;
    if (!rep_next(ed, &ed->rep_from, &ed->rep_wrapped, ed->rep_stop, &p)) {
        rep_finish(ed, NULL);
        return;
    }
    ed->rep_at = p;
    ed->selecting = true;
    ed->shift_sel = false;
    ed->mark = p;
    ed->cursor = p + strlen(ed->last_find);
    ed->replacing = EDITOR_REP_EACH;
    ask_replace(ed);
}

// Replace the match at rep_at. False, after saying why, if the text can't grow by the difference.
static bool rep_one(editor_t *ed) {
    size_t qn = strlen(ed->last_find), wn = ed->with_len, p = ed->rep_at;
    if (wn > qn && !reserve(ed, wn - qn, 0)) {
        char m[80], l[24];
        snprintf(m, sizeof(m), "can't replace: no room past %s",
                 limit_words(ed, l, sizeof(l)));
        editor_message(ed, m);
        return false;
    }
    delete(ed, p, qn);
    ed->cursor = p;
    insert(ed, ed->with, wn);
    if (ed->rep_wrapped)                    // the place it stops at moved with the text
        ed->rep_stop = ed->rep_stop - qn + wn;
    ed->rep_from = ed->rep_last = p + wn;   // what was put in is never searched again
    ed->rep_done++;
    return true;
}

// The matches left, this one included, as the replace would go through them.
static size_t rep_count(const editor_t *ed) {
    size_t from = ed->rep_at, p, n = 0, qn = strlen(ed->last_find);
    bool wrapped = ed->rep_wrapped;
    while (rep_next(ed, &from, &wrapped, ed->rep_stop, &p)) {
        n++;
        from = p + qn;
    }
    return n;
}

static void rep_begin(editor_t *ed) {
    ed->rep_start_cursor = ed->rep_from = ed->rep_stop = ed->cursor;
    ed->rep_wrapped = false;
    ed->rep_done = ed->rep_skipped = 0;
    rep_advance(ed);
}

static editor_action_t replace_key(editor_t *ed, int key) {
    switch (ed->replacing) {
    case EDITOR_REP_WHAT: {
        prompt_result_t p = prompt_key(&ed->prompt, key);
        if (p == PROMPT_CANCEL || (p == PROMPT_ENTER && !ed->prompt.len)) {
            ed->replacing = EDITOR_REP_NONE;
            editor_message(ed, "");
        } else if (p == PROMPT_ENTER) {
            memcpy(ed->last_find, ed->prompt.text, ed->prompt.len + 1);
            ed->replacing = EDITOR_REP_WITH;
            prompt_ask(&ed->prompt, "With: ", NULL, EDITOR_FIND_MAX, CTRL('R'));
        }
        break;
    }
    case EDITOR_REP_WITH: {
        prompt_result_t p = prompt_key(&ed->prompt, key);
        if (p == PROMPT_CANCEL) {
            ed->replacing = EDITOR_REP_NONE;
            editor_message(ed, "");
        } else if (p == PROMPT_ENTER) {     // empty: the matches are deleted
            memcpy(ed->with, ed->prompt.text, ed->prompt.len + 1);
            ed->with_len = ed->prompt.len;
            ed->prompt.len = 0;             // the search is last_find now, not the prompt's text
            ed->prompt.text[0] = '\0';
            rep_begin(ed);
        }
        break;
    }
    case EDITOR_REP_EACH: {
        prompt_result_t r = prompt_key(&ed->prompt, key);
        int c = r == PROMPT_CHOSE ? prompt_choice(&ed->prompt) : 0;
        if (c == 'y') {
            size_t p = ed->rep_at;
            sel_clear(ed);
            if (!rep_one(ed)) {
                char why[sizeof(ed->prompt.msg)];
                memcpy(why, ed->prompt.msg, sizeof(why));
                rep_finish(ed, why);
                break;
            }
            ed->undo_kind = EDITOR_UNDO_REPLACE;    // this one, like a paste
            ed->undo_done = false;
            ed->undo_pos = p;
            ed->undo_len = ed->with_len;
            memcpy(ed->undo_old, ed->last_find, sizeof(ed->undo_old));
            memcpy(ed->undo_new, ed->with, sizeof(ed->undo_new));
            rep_advance(ed);
        } else if (c == 'n') {
            sel_clear(ed);
            ed->rep_skipped++;
            ed->rep_from = ed->rep_at + strlen(ed->last_find);
            rep_advance(ed);
        } else if (c == 'a') {
            size_t n = rep_count(ed), qn = strlen(ed->last_find), wn = ed->with_len;
            if (wn > qn && n > room(ed) / (wn - qn)) {
                char m[128], l[24];
                snprintf(m, sizeof(m), "can't replace all %zu: no room past %s", n,
                         limit_words(ed, l, sizeof(l)));
                rep_finish(ed, m);
                break;
            }
            ed->rep_all = n;
            ed->replacing = EDITOR_REP_ALL;
            char m[96];
            snprintf(m, sizeof(m), "replace all %zu? It can't be undone. Y/N", n);
            prompt_choose(&ed->prompt, m, "yn");
        } else if (r == PROMPT_CANCEL) {
            rep_finish(ed, ed->rep_done || ed->rep_skipped ? NULL : "nothing replaced");
        }                                   // any other key: the question stays
        break;
    }
    case EDITOR_REP_ALL: {
        // All in this one key: each replacement moves the gap (O(len) memmove in all) and the
        // matches are scanned twice (rep_count, then here), O(len * qn) each.
        prompt_result_t r = prompt_key(&ed->prompt, key);
        if (r == PROMPT_CHOSE && prompt_choice(&ed->prompt) == 'y') {
            sel_clear(ed);
            ed->undo_kind = EDITOR_UNDO_NONE;       // replace-all can't be undone
            for (;;) {
                rep_one(ed);                        // fits: checked for all of them
                size_t p;
                if (!rep_next(ed, &ed->rep_from, &ed->rep_wrapped, ed->rep_stop, &p))
                    break;
                ed->rep_at = p;
            }
            rep_finish(ed, NULL);
        } else if (r == PROMPT_CHOSE || r == PROMPT_CANCEL) {
            ed->replacing = EDITOR_REP_EACH;        // back to this match's question
            ask_replace(ed);
        }
        break;
    }
    }
    return EDITOR_NONE;
}

static editor_action_t handle_key(editor_t *ed, int key) {
    changed(ed);
    if (ed->finding)
        return find_key(ed, key);
    if (ed->replacing)
        return replace_key(ed, key);
    bool armed = ed->quit_armed;
    ed->quit_armed = false;
    prompt_message(&ed->prompt, "");
    bool keep_col = false, edit = false;
    size_t len = editor_len(ed);

    // Shift + a movement: extend the selection (start one at the cursor); a movement without
    // Shift ends one that Shift started. One the mark started (Ctrl-^) extends with any.
    int plain = keys_unshift(key);
    if (movement(plain)) {
        if (plain != key && !ed->selecting) {
            ed->selecting = ed->shift_sel = true;
            ed->mark = ed->cursor;
        } else if (plain == key && ed->shift_sel) {
            sel_clear(ed);
        }
        key = plain;
    } else if ((key == 0x7f || key == '\b' || key == KEY_DELETE || key == CTRL('D')) &&
               delete_selection(ed)) {
        key = -1;                               // done: no key's case below
    } else if (key == '\r' || key == '\t' || key == 0x7f || key == '\b' || key == KEY_DELETE ||
               key == CTRL('D') || (key >= 0x20 && key <= 0xff)) {
        sel_clear(ed);                          // an edit: the selection goes, and the undo below
        edit = true;
    }

    switch (key) {
    case 0x1e:                                  // Ctrl-^ (Ctrl-6)
    case 0x00:                                  // Ctrl-Space
        if (ed->selecting) {
            sel_clear(ed);
            editor_message(ed, "mark unset");
        } else {
            ed->selecting = true;
            ed->shift_sel = false;
            ed->mark = ed->cursor;
            editor_message(ed, "mark set: move, then Ctrl-K cuts, Ctrl-C copies, Del deletes; "
                               "Ctrl-G cancels");
        }
        return EDITOR_NONE;
    case CTRL('G'):
        sel_clear(ed);
        return EDITOR_NONE;
    case CTRL('K'):
        cut(ed);
        break;
    case CTRL('U'):
        paste(ed);
        break;
    case CTRL('Z'):
        undo(ed);
        break;
    case CTRL('Q'):
    case CTRL('X'):
        if (ed->modified && !armed) {
            ed->quit_armed = true;
            editor_message(ed, "unsaved changes: Ctrl-Q again to quit without saving");
            return EDITOR_NONE;
        }
        return EDITOR_QUIT;
    case CTRL('S'):
    case CTRL('O'):
        return EDITOR_SAVE;
    case CTRL('R'):
        sel_clear(ed);
        ed->replacing = EDITOR_REP_WHAT;            // the last search, kept with Enter
        prompt_ask(&ed->prompt, "Replace: ", ed->last_find, EDITOR_FIND_MAX, CTRL('R'));
        return EDITOR_NONE;
    case CTRL('F'):
    case CTRL('W'):
        ed->finding = true;
        prompt_ask(&ed->prompt, "Search: ", NULL, EDITOR_FIND_MAX, CTRL('F'));
        return EDITOR_NONE;
    case CTRL('L'):
        editor_invalidate(ed);
        return EDITOR_RESIZE;
    case CTRL('C'):
        copy(ed);
        return EDITOR_NONE;
    case '\r':
        insert(ed, "\n", 1);
        break;
    case '\t':
        insert(ed, "\t", 1);
        break;
    case 0x7f:
    case '\b':
        if (ed->cursor > 0) {
            size_t p = prev_pos(ed, ed->cursor);
            delete(ed, p, ed->cursor - p);
            ed->cursor = p;
        }
        break;
    case KEY_DELETE:
    case CTRL('D'):
        if (ed->cursor < len)
            delete(ed, ed->cursor, next_pos(ed, ed->cursor) - ed->cursor);
        break;
    case KEY_LEFT:
        ed->cursor = prev_pos(ed, ed->cursor);
        break;
    case KEY_RIGHT:
        ed->cursor = next_pos(ed, ed->cursor);
        break;
    case KEY_WORD_LEFT:
        word_left(ed);
        break;
    case KEY_WORD_RIGHT:
        word_right(ed);
        break;
    case KEY_CTRL_HOME:
        ed->cursor = 0;
        break;
    case KEY_CTRL_END:
        ed->cursor = len;
        break;
    case KEY_UP:
        want_now(ed);
        line_up(ed);
        keep_col = true;
        break;
    case KEY_DOWN:
        want_now(ed);
        line_down(ed);
        keep_col = true;
        break;
    case KEY_PGUP:
    case KEY_PGDN:
        want_now(ed);
        for (int i = 0; i < text_rows(ed) - 1; i++) {
            size_t was = ed->cursor;
            key == KEY_PGUP ? line_up(ed) : line_down(ed);
            if (ed->cursor == was)          // the first or the last line: no further
                break;
        }
        keep_col = true;
        break;
    case KEY_HOME:
    case CTRL('A'):
        ed->cursor = line_start(ed, ed->cursor);
        break;
    case KEY_END:
    case CTRL('E'):
        ed->cursor = line_end(ed, ed->cursor);
        break;
    default:
        if (key >= 0x20 && key <= 0xff && key != 0x7f) {
            char c = (char)key;             // UTF-8 arrives a byte at a time
            insert(ed, &c, 1);
        }
        break;
    }
    if (edit && editor_len(ed) != len)          // not if it was refused, or had nothing to delete
        ed->undo_kind = EDITOR_UNDO_NONE;
    if (!keep_col)
        ed->want_stale = true;
    return EDITOR_NONE;
}

editor_action_t editor_key(editor_t *ed, int key) {
    walk = 0;
    editor_action_t action = handle_key(ed, key);
    // A save writes the whole text to the card: a pass's share by itself.
    ed->walked += action == EDITOR_SAVE ? EDITOR_PASS_WALK : walk;
    return action;
}

bool editor_pass_full(editor_t *ed) {
    if (ed->walked < EDITOR_PASS_WALK)
        return false;
    ed->walked = 0;
    return true;
}

// --- screen --------------------------------------------------------------------------------------

// Keep the cursor on screen.
static void scroll(editor_t *ed) {
    int rows = text_rows(ed);
    size_t cols = (size_t)ed->scr.cols;
    if (ed->top > editor_len(ed))
        ed->top = line_start(ed, editor_len(ed));
    else if (ed->top > 0 && at(ed, ed->top - 1) != '\n')
        ed->top = line_start(ed, ed->top);      // text above it changed length (replace, undo)
    if (ed->cursor < ed->top) {
        ed->top = line_start(ed, ed->cursor);
    } else {
        size_t n = count_lines(ed, ed->top, ed->cursor);
        for (; n >= (size_t)rows; n--)
            ed->top = line_end(ed, ed->top) + 1;
    }
    size_t col = col_of(ed, ed->cursor), w = 1;
    if (ed->cursor < editor_len(ed) && at(ed, ed->cursor) != '\n') {
        w = unit_at(ed, ed->cursor, col).width;
        if (w > cols)
            w = 1;
    }
    if (col < ed->col_off)                  // back to the left: the start of the line if it fits
        ed->col_off = col + w <= cols ? 0 : col;
    else if (col + w > ed->col_off + cols)
        ed->col_off = col + w - cols;       // all of the character under the cursor
}

static void begin_frame(void *ctx) {
    scroll(ctx);
}

// One text row: the line starting at `line`, from column col_off (screen_unit_out() shows a wide
// character cut by either edge as spaces). The selection in reverse video (#748), switched on
// and off only around the units on screen; a selected newline shows as one reversed space after
// the line, so a selection of whole lines can be seen.
static size_t text_row(const editor_t *ed, size_t line, char *out, size_t n) {
    size_t len = editor_len(ed), col = 0, left = ed->col_off, right = left + (size_t)ed->scr.cols;
    size_t sf = 0, st = 0;
    bool sel = sel_range(ed, &sf, &st), on = false;
    size_t p = line;
    for (; p < len && at(ed, p) != '\n' && col < right;) {
        unsigned char s[SCREEN_UNIT_MAX];
        unit_t u = screen_unit(s, unit_bytes_at(ed, p, s), col);
        bool in = sel && p >= sf && p < st;
        if (in != on && col + u.width > left) {
            n = in ? screen_put(out, n, "\x1b[7m", 4) : screen_put(out, n, "\x1b[m", 3);
            on = in;
        }
        n = screen_unit_out(out, n, s, u, col, left, right);
        col += u.width;
        p += u.len;
    }
    if (sel && p < len && at(ed, p) == '\n' && p >= sf && p < st && col >= left && col < right) {
        if (!on)
            n = screen_put(out, n, "\x1b[7m", 4);
        out[n++] = ' ';
        on = true;
    }
    if (on)
        n = screen_put(out, n, "\x1b[m", 3);
    return n;
}

static size_t status_row(const editor_t *ed, char *out, size_t n) {
    char left[96], right[96];
    size_t line = count_lines(ed, 0, ed->cursor) + 1, lines = count_lines(ed, 0, editor_len(ed)) + 1;
    snprintf(left, sizeof(left), " %s%s", ed->name, ed->modified ? " [modified]" : "");
    int r = 0;
    if (ed->log_waiting)
        r = snprintf(right, sizeof(right), "%d log message%s held (dmesg) | ", ed->log_waiting,
                     ed->log_waiting == 1 ? "" : "s");
    size_t sf, st;
    if (sel_range(ed, &sf, &st))
        r += snprintf(right + r, sizeof(right) - (size_t)r, "%zu selected | ", st - sf);
    snprintf(right + r, sizeof(right) - (size_t)r, "line %zu/%zu col %zu ", line, lines,
             col_of(ed, ed->cursor) + 1);
    size_t cols = (size_t)ed->scr.cols, rl = strlen(right);
    if (rl > cols)
        rl = cols;
    n = screen_put(out, n, "\x1b[7m", 4);
    size_t used;
    n = screen_put_text(out, n, left, cols - rl, &used);
    for (; used < cols - rl; used++)
        out[n++] = ' ';
    n = screen_put(out, n, right + strlen(right) - rl, rl);
    return screen_put(out, n, "\x1b[m", 3);
}

static size_t message_row(const editor_t *ed, char *out, size_t n) {
    return prompt_row(&ed->prompt, out, n, (size_t)ed->scr.cols);
}

// Screen row r (0-based): a text row (walking the lines from the top as the rows go), the status
// bar, or the message line.
static size_t render_row(void *ctx, int r, char *out) {
    editor_t *ed = ctx;
    size_t n = screen_row_start(r, out);
    if (r == 0) {
        ed->draw_line = ed->top;
        ed->draw_past_end = false;
    }
    if (r < text_rows(ed)) {
        if (ed->draw_past_end) {
            out[n++] = '~';
        } else {
            n = text_row(ed, ed->draw_line, out, n);
            size_t e = line_end(ed, ed->draw_line);
            if (e < editor_len(ed))
                ed->draw_line = e + 1;
            else
                ed->draw_past_end = true;
        }
    } else if (r == text_rows(ed)) {
        n = status_row(ed, out, n);
    } else {
        n = message_row(ed, out, n);
    }
    return n;
}

static void cursor_at(void *ctx, int *row, int *col, bool *shown) {
    editor_t *ed = ctx;
    *shown = true;
    if (prompt_cursor(&ed->prompt, (size_t)ed->scr.cols, col)) {
        *row = ed->scr.rows;
    } else {
        *row = (int)count_lines(ed, ed->top, ed->cursor) + 1;
        *col = (int)(col_of(ed, ed->cursor) - ed->col_off) + 1;
    }
}

size_t editor_draw(editor_t *ed, char *out, size_t cap) {
    return screen_draw(&ed->scr, out, cap);
}

bool editor_drawn(const editor_t *ed) {
    return screen_drawn(&ed->scr);
}
