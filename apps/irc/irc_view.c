// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The irc program's screen (see irc_view.h).

#include "irc_view.h"

#include <stdio.h>
#include <string.h>

#define CTRL(c) ((c) & 0x1f)
#define PROMPT  "> "
#define INDENT  2               // columns in front of a line's second row and on

// The log's rows on screen: all but the status row and the typed line.
static size_t log_rows(const irc_view_t *v) {
    return (size_t)ui_screen_rows(v->scr) - 2;
}

// --- rows --------------------------------------------------------------------------------------------

// Where the row that starts at `at` of `s` ends: after the last space that fits, or where the
// columns do when there is none in it. At least one character.
static size_t row_end(const char *s, size_t len, size_t at, size_t cols) {
    size_t width = at ? cols - INDENT : cols, col = 0, space = 0, p = at, n, wide;
    while (p < len) {
        n = ui_char(s + p, len - p, col, &wide);
        if (col + wide > width)
            return space ? space : p > at ? p : p + n;
        col += wide;
        p += n;
        if (s[p - 1] == ' ')
            space = p;
    }
    return len;
}

// The row after r; false (r unchanged) if there is none.
static bool row_next(const irc_view_t *v, irc_row_t *r) {
    const irc_log_t *l = &v->c->log;
    if (r->line >= irc_log_end(l))
        return false;
    const char *s = irc_log_line(l, r->line);
    size_t len = strlen(s), end = row_end(s, len, r->at, (size_t)ui_screen_cols(v->scr));
    if (end < len) {
        r->at = end;
    } else if (r->line + len + 1 < irc_log_end(l)) {
        r->line += len + 1;
        r->at = 0;
    } else {
        return false;
    }
    return true;
}

// The last row of the line at `line` that starts before byte `before` of it.
static size_t last_row(const irc_view_t *v, size_t line, size_t before) {
    const char *s = irc_log_line(&v->c->log, line);
    size_t len = strlen(s), at = 0, end;
    while ((end = row_end(s, len, at, (size_t)ui_screen_cols(v->scr))) < len && end < before)
        at = end;
    return at;
}

// The row before r; false if there is none.
static bool row_prev(const irc_view_t *v, irc_row_t *r) {
    if (r->at) {
        r->at = last_row(v, r->line, r->at);
        return true;
    }
    size_t line = irc_log_before(&v->c->log, r->line);
    if (line == r->line)
        return false;
    r->line = line;
    r->at = last_row(v, line, SIZE_MAX);
    return true;
}

// The last screenful's first row.
static irc_row_t bottom(const irc_view_t *v) {
    const irc_log_t *l = &v->c->log;
    irc_row_t r = {.line = irc_log_end(l)};
    for (size_t n = log_rows(v); n && row_prev(v, &r); n--)
        ;
    return r;
}

// Another width has other rows.
static void fit(irc_view_t *v) {
    if (v->cols != ui_screen_cols(v->scr))
        v->top.at = 0;
    v->cols = ui_screen_cols(v->scr);
}

static void scroll(irc_view_t *v, int rows) {
    fit(v);
    if (v->top.line < v->c->log.first)              // its line is gone
        v->top = (irc_row_t){.line = v->c->log.first};
    for (; rows < 0 && row_prev(v, &v->top); rows++)
        ;
    for (; rows > 0 && row_next(v, &v->top); rows--)
        ;
    irc_row_t b = bottom(v);
    v->follow = v->top.line > b.line || (v->top.line == b.line && v->top.at >= b.at);
    ui_screen_changed(v->scr);
}

// --- drawing -----------------------------------------------------------------------------------------

static void begin(void *ctx) {
    irc_view_t *v = ctx;
    fit(v);
    if (v->follow)
        v->top = bottom(v);
    else if (v->top.line < v->c->log.first)
        v->top = (irc_row_t){.line = v->c->log.first};
    v->next = v->top;
    v->seen = irc_log_end(&v->c->log);
    ui_line_cursor(v->typed, PROMPT, (size_t)ui_screen_cols(v->scr));
}

static size_t status_row(const irc_view_t *v, char *out, size_t n, size_t cols) {
    if (v->message)
        return ui_put_text(out, n, v->message, cols, NULL);
    const irc_client_t *c = v->c;
    char name[IRC_NAME_MAX], nick[IRC_NAME_MAX], left[3 * IRC_NAME_MAX + 32], right[80];
    if (c->current >= 0)
        irc_plain_name(name, sizeof(name), c->target[c->current].name);
    irc_plain_name(nick, sizeof(nick), c->s.nick);
    snprintf(left, sizeof(left), " %s%s | %s on %s", c->current >= 0 ? name : "(no channel)",
             c->current >= 0 && !c->target[c->current].in ? " (not in it)" : "", nick,
             v->where);
    unsigned others = 0;
    for (unsigned i = 0; i < c->targets; i++)
        others += c->target[i].unread != 0;
    int w = 0;
    right[0] = '\0';
    if (v->state[0])
        w += snprintf(right + w, sizeof(right) - (size_t)w, "%s | ", v->state);
    if (others)
        w += snprintf(right + w, sizeof(right) - (size_t)w, "%u more with news | ", others);
    snprintf(right + w, sizeof(right) - (size_t)w, "%s ", v->follow ? "/help" : "scrolled: PgDn");
    return ui_status_row(out, n, cols, left, right);
}

static size_t render(void *ctx, int row, char *out, size_t n, size_t cols) {
    irc_view_t *v = ctx;
    int rows = ui_screen_rows(v->scr);
    if (row == rows - 1)
        return ui_line_row(v->typed, PROMPT, out, n, cols);
    if (row == rows - 2)
        return status_row(v, out, n, cols);
    const irc_log_t *l = &v->c->log;
    // The log may have moved on since the frame began: what is gone is an empty row.
    if (v->next.line >= irc_log_end(l))
        return n;
    if (v->next.line >= l->first) {
        const char *s = irc_log_line(l, v->next.line);
        size_t len = strlen(s), at = v->next.at, end = row_end(s, len, at, cols);
        if (at)
            n = ui_put(out, n, "  ", INDENT);
        n = ui_put_line(out, n, s + at, end - at, 0, at ? cols - INDENT : cols);
        if (!row_next(v, &v->next))
            v->next.line = SIZE_MAX;
    }
    return n;
}

static bool cursor(void *ctx, int *row, int *col) {
    irc_view_t *v = ctx;
    *row = ui_screen_rows(v->scr);
    *col = ui_line_cursor(v->typed, PROMPT, (size_t)ui_screen_cols(v->scr));
    return true;
}

// --- the view ----------------------------------------------------------------------------------------

bool irc_view_init(irc_view_t *v, const irc_client_t *c, const char *where) {
    memset(v, 0, sizeof(*v));
    v->c = c;
    v->where = where;
    v->follow = true;
    ui_drawing d = { .size = sizeof(d), .begin = begin, .row = render, .cursor = cursor, .ctx = v };
    v->typed = ui_line_new(IRC_VIEW_LINE);
    v->scr = ui_screen_new(&d);
    return v->typed && v->scr;
}

void irc_view_state(irc_view_t *v, const char *state) {
    snprintf(v->state, sizeof(v->state), "%s", state);
    irc_view_log_changed(v);
}

void irc_view_log_changed(irc_view_t *v) {
    v->behind = true;
}

void irc_view_message(irc_view_t *v, const char *text) {
    v->message = text;
    ui_screen_changed(v->scr);
}

bool irc_view_line(const irc_view_t *v, char *out) {
    return ui_line_text(v->typed, out);
}

void irc_view_clear_line(irc_view_t *v) {
    ui_line_clear(v->typed);
    ui_screen_changed(v->scr);
}

irc_view_did_t irc_view_key(irc_view_t *v, int key) {
    v->message = NULL;
    int page = (int)log_rows(v) - 1;
    ui_screen_changed(v->scr);
    switch (ui_unshift(key)) {
    case '\r':
    case '\n':
        return IRC_VIEW_ENTER;
    case UI_KEY_PGUP:
        scroll(v, page > 0 ? -page : -1);
        break;
    case UI_KEY_PGDN:
        scroll(v, page > 0 ? page : 1);
        break;
    case UI_KEY_UP:
        scroll(v, -1);
        break;
    case UI_KEY_DOWN:
        scroll(v, 1);
        break;
    case UI_KEY_CTRL_END:
        v->follow = true;
        break;
    case CTRL('N'):
        return IRC_VIEW_NEXT;
    case CTRL('P'):
        return IRC_VIEW_PREV;
    case CTRL('O'):
        return IRC_VIEW_CHANNELS;
    case CTRL('Q'):
    case CTRL('X'):
        return IRC_VIEW_LEAVE;
    default:
        ui_line_key(v->typed, key);
        break;
    }
    return IRC_VIEW_NONE;
}
