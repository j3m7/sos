// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The irc program's screen (see irc_view.h).

#include "irc_view.h"

#include <stdio.h>
#include <string.h>

#include "shell/keys.h"

#define CTRL(c) ((c) & 0x1f)
#define PROMPT  "> "
#define INDENT  2               // columns in front of a line's second row and on

// The log's rows on screen: all but the status row and the typed line.
static size_t log_rows(const irc_view_t *v) {
    return (size_t)v->scr.rows - 2;
}

// --- rows --------------------------------------------------------------------------------------------

// Where the row that starts at `at` of `s` ends: after the last space that fits, or where the
// columns do when there is none in it. At least one character.
static size_t row_end(const char *s, size_t len, size_t at, size_t cols) {
    size_t width = at ? cols - INDENT : cols, col = 0, space = 0, p = at;
    while (p < len) {
        unit_t u = screen_unit((const unsigned char *)s + p, len - p, col);
        if (col + u.width > width)
            return space ? space : p > at ? p : p + u.len;
        col += u.width;
        p += u.len;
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
    size_t len = strlen(s), end = row_end(s, len, r->at, (size_t)v->scr.cols);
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
    while ((end = row_end(s, len, at, (size_t)v->scr.cols)) < len && end < before)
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

static void scroll(irc_view_t *v, int rows) {
    if (v->top.line < v->c->log.first)              // its line is gone
        v->top = (irc_row_t){.line = v->c->log.first};
    for (; rows < 0 && row_prev(v, &v->top); rows++)
        ;
    for (; rows > 0 && row_next(v, &v->top); rows--)
        ;
    irc_row_t b = bottom(v);
    v->follow = v->top.line > b.line || (v->top.line == b.line && v->top.at >= b.at);
    screen_changed(&v->scr);
}

// --- drawing -----------------------------------------------------------------------------------------

static void begin(void *ctx) {
    irc_view_t *v = ctx;
    if (v->follow)
        v->top = bottom(v);
    else if (v->top.line < v->c->log.first)
        v->top = (irc_row_t){.line = v->c->log.first};
    v->next = v->top;
    v->seen = irc_log_end(&v->c->log);
    ui_line_cursor(&v->typed, PROMPT, (size_t)v->scr.cols);
}

static size_t status_row(const irc_view_t *v, char *out, size_t n) {
    size_t cols = (size_t)v->scr.cols;
    if (prompt_shown(&v->prompt))
        return prompt_row(&v->prompt, out, n, cols);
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

static size_t render(void *ctx, int row, char *out) {
    irc_view_t *v = ctx;
    size_t n = screen_row_start(row, out), cols = (size_t)v->scr.cols;
    if (row == v->scr.rows - 1)
        return ui_line_row(&v->typed, PROMPT, out, n, cols);
    if (row == v->scr.rows - 2)
        return status_row(v, out, n);
    const irc_log_t *l = &v->c->log;
    // The log may have moved on since the frame began: what is gone is an empty row.
    if (v->next.line >= irc_log_end(l))
        return n;
    if (v->next.line >= l->first) {
        const char *s = irc_log_line(l, v->next.line);
        size_t len = strlen(s), at = v->next.at, end = row_end(s, len, at, cols);
        if (at)
            n = screen_put(out, n, "  ", INDENT);
        n = screen_text(out, n, (const unsigned char *)s + at, end - at, 0,
                        at ? cols - INDENT : cols);
        if (!row_next(v, &v->next))
            v->next.line = SIZE_MAX;
    }
    return n;
}

static void cursor(void *ctx, int *row, int *col, bool *shown) {
    irc_view_t *v = ctx;
    *row = v->scr.rows;
    *col = ui_line_cursor(&v->typed, PROMPT, (size_t)v->scr.cols);
    *shown = true;
}

// --- the view ----------------------------------------------------------------------------------------

void irc_view_init(irc_view_t *v, const irc_client_t *c, const char *where) {
    memset(v, 0, sizeof(*v));
    v->c = c;
    v->where = where;
    v->follow = true;
    ui_line_init(&v->typed, IRC_VIEW_LINE);
    prompt_init(&v->prompt);
    screen_init(&v->scr, begin, render, cursor, v);
}

void irc_view_resize(irc_view_t *v, int rows, int cols) {
    int was = v->scr.cols;
    screen_resize(&v->scr, rows, cols);
    if (v->scr.cols != was)
        v->top.at = 0;                  // another width has other rows
}

void irc_view_state(irc_view_t *v, const char *state) {
    snprintf(v->state, sizeof(v->state), "%s", state);
    irc_view_log_changed(v);
}

void irc_view_log_changed(irc_view_t *v) {
    v->behind = true;
}

bool irc_view_line(const irc_view_t *v, char *out) {
    return ui_line_text(&v->typed, out);
}

void irc_view_clear_line(irc_view_t *v) {
    ui_line_clear(&v->typed);
    screen_changed(&v->scr);
}

irc_view_did_t irc_view_key(irc_view_t *v, int key) {
    (void)prompt_key(&v->prompt, key);      // a message goes with the next key
    int page = (int)log_rows(v) - 1;
    screen_changed(&v->scr);
    switch (keys_unshift(key)) {
    case '\r':
    case '\n':
        return IRC_VIEW_ENTER;
    case KEY_PGUP:
        scroll(v, page > 0 ? -page : -1);
        break;
    case KEY_PGDN:
        scroll(v, page > 0 ? page : 1);
        break;
    case KEY_UP:
        scroll(v, -1);
        break;
    case KEY_DOWN:
        scroll(v, 1);
        break;
    case KEY_CTRL_END:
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
        ui_line_key(&v->typed, key);
        break;
    }
    return IRC_VIEW_NONE;
}
