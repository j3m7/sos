// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What libscreen.h offers, over the firmware's list, pager and editor (src/edit) and view.c. Those keep their own names: the
// library shows none but the list in offers.txt. What a program may keep a number of is checked here against theirs.

#include "libscreen.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edit/editor.h"
#include "edit/list.h"
#include "edit/pager.h"
#include "line.h"
#include "view.h"

_Static_assert(UI_FAILED == VIEW_FAILED && (int)UI_IDLE == (int)KEYS_NONE && UI_NONE == (int)LIST_NONE && UI_OPEN == (int)LIST_OPEN &&
               UI_KEY == (int)LIST_KEY && UI_QUIT == (int)LIST_QUIT && UI_ANSWER == (int)LIST_ANSWER, "the answers' numbers");
_Static_assert((int)UI_KEY_UP == KEY_UP && (int)UI_KEY_LEFT == KEY_LEFT && (int)UI_KEY_DELETE == KEY_DELETE && (int)UI_KEY_PGDN == KEY_PGDN &&
               (int)UI_KEY_WORD_RIGHT == KEY_WORD_RIGHT && (int)UI_KEY_WORD_BACKSPACE == KEY_WORD_BACKSPACE &&
               (int)UI_KEY_CTRL_END == KEY_CTRL_END && (int)UI_KEY_RESIZED == KEY_RESIZED, "the keys' numbers");
_Static_assert(sizeof(ui_text) == 5 * sizeof(size_t), "no gap in a structure of a program's: what is in one isn't zero, and a library before it would refuse it");
_Static_assert(UI_BOLD == LIST_BOLD && UI_DIM == LIST_DIM && UI_UNDERLINE == LIST_UNDERLINE && UI_NO_ROW == LIST_NO_ROW && UI_KEEP == LIST_KEEP,
               "a list's numbers");

struct ui_screen {
    screen_t *scr;
    void (*resize)(void *of, int rows, int cols);
    bool (*busy)(const void *of);               // a search is under way; NULL: there is none
    void (*step)(void *of, uint64_t now_us);
    void *of;
};
struct ui_list {
    ui_screen on;
    list_t l;
    ui_answer answer;
};
struct ui_pager {
    ui_screen on;
    pager_t p;
    const char *keys;
    const int *codes;
    int key;
};
struct ui_edit {
    ui_screen on;
    editor_t e;
};
typedef struct {
    ui_screen on;
    screen_t s;
    ui_drawing d;
} own_t;

// A structure the program filled in, as this library knows it: what an older program hasn't is zero. False, and errno, if the
// program set a field that isn't known here.
static bool take(void *to, size_t known, const void *from) {
    size_t has;
    memcpy(&has, from, sizeof has);
    if (has < sizeof has)
        return errno = EINVAL, false;
    for (size_t i = known; i < has; i++)
        if (((const unsigned char *)from)[i])
            return errno = ENOSYS, false;
    memset(to, 0, known);
    memcpy(to, from, has < known ? has : known);
    return true;
}

// --- the screen --------------------------------------------------------------------------------------

int ui_open(void) { return view_open(); }
int ui_close(void) { return view_close(); }
int ui_screen_rows(const ui_screen *s) { return s->scr->rows; }
int ui_screen_cols(const ui_screen *s) { return s->scr->cols; }
int ui_unshift(int key) { return keys_unshift(key); }
void ui_ctrl_c_ends(void) { view_ctrl_c_ends(); }
bool ui_interrupted(void) { return view_interrupted(); }
void ui_ctrl_c_in_turn(bool on) { view_ctrl_c_in_turn(on); }

bool ui_screen_busy(const ui_screen *s) { return s->busy && s->busy(s->of); }

int ui_key(ui_screen *s, int ms) {
    int key;
    for (;;) {
        bool busy = ui_screen_busy(s);
        key = busy ? view_key_stop(s->scr) : view_key(s->scr, ms);
        if (!busy || key != KEYS_NONE)
            break;
        s->step(s->of, view_now_us());
        if (ms >= 0 && ui_screen_busy(s))       // its last step: what it found is shown, and keys that waited are there
            return UI_IDLE;
    }
    if (key == KEY_RESIZED)
        s->resize(s->of, view_rows(), view_cols());
    return key;
}

// --- a list ------------------------------------------------------------------------------------------

static void resize_list(void *l, int rows, int cols) { list_resize(l, rows, cols); }
static bool busy_list(const void *l) { return list_busy(l); }
static void step_list(void *l, uint64_t now_us) { list_step(l, now_us); }

static void make_list(ui_list *l, const char *title, list_source_t rows, const char *keys, const int *codes) {
    l->on = (ui_screen){ list_screen(&l->l), resize_list, busy_list, step_list, &l->l };
    list_init(&l->l, title, rows, keys);
    list_bind(&l->l, codes);
}

ui_list *ui_list_new(const char *title, const ui_rows *rows, const char *keys, const int *codes) {
    ui_rows r;
    if (!take(&r, sizeof r, rows))
        return NULL;
    if (!r.count || !r.row)
        return errno = EINVAL, NULL;
    ui_list *l = malloc(sizeof *l);
    if (!l)
        return NULL;
    make_list(l, title, (list_source_t){ .count = r.count, .row = r.row, .attr = r.attr, .window = r.window, .ctx = r.ctx }, keys, codes);
    return l;
}

void ui_list_free(ui_list *l) { free(l); }
int ui_list_key(ui_list *l, int key) {
    if (key == KEY_RESIZED)                     // ui_key() did it
        return UI_NONE;
    int did = (int)list_key(&l->l, key);
    return did == (int)LIST_RESIZE ? UI_NONE : did;     // SOS says a new size by itself
}
int ui_list_next(ui_list *l, int ms) {
    int key = ui_key(&l->on, ms);
    return key == UI_FAILED || key == UI_IDLE ? key : ui_list_key(l, key);
}
ui_screen *ui_list_screen(ui_list *l) { return &l->on; }
int ui_list_last_key(const ui_list *l) { return list_last_key(&l->l); }
bool ui_list_for_tagged(const ui_list *l) { return list_for_tagged(&l->l); }
size_t ui_list_cursor(const ui_list *l) { return list_cursor(&l->l); }
void ui_list_goto(ui_list *l, size_t i) { list_goto(&l->l, i); }
void ui_list_redraw(ui_list *l) { list_redraw(&l->l); }
void ui_list_changed(ui_list *l, size_t cursor) { list_changed(&l->l, cursor); }
void ui_list_title(ui_list *l, const char *title) { list_set_title(&l->l, title); }
void ui_list_status(ui_list *l, const char *text) { list_set_status(&l->l, text); }
void ui_list_empty(ui_list *l, const char *text) { list_set_empty(&l->l, text); }
void ui_list_message(ui_list *l, const char *text) { list_message(&l->l, text); }
bool ui_list_has_message(const ui_list *l) { return list_has_message(&l->l); }
bool ui_list_ask(ui_list *l, int id, const char *label, const char *prefill, size_t most) { return list_ask(&l->l, id, label, prefill, most); }
bool ui_list_choose(ui_list *l, int id, const char *question, const char *keys) { return list_choose(&l->l, id, question, keys); }
const ui_answer *ui_list_answer(ui_list *l) {
    const list_answer_t *a = list_answer(&l->l);
    l->answer = (ui_answer){ .id = a->id, .cancelled = a->cancelled, .text = a->text, .choice = a->choice };
    return &l->answer;
}

static const char *const *page_row;
static size_t page_rows;

static size_t page_count(void *ctx) { return (void)ctx, page_rows; }
static void page_text(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    snprintf(out, cap, "%s", page_row[i]);
}

int ui_page(const char *title, const char *const *row, size_t n) {
    static ui_list page;
    static const int back[] = { KEY_LEFT, 0 };
    page_row = row;
    page_rows = n;
    make_list(&page, title, (list_source_t){ .count = page_count, .row = page_text }, "h?", back);
    for (int did; (did = ui_list_next(&page, -1)) != UI_FAILED;)
        if (did == UI_QUIT || did == UI_KEY || did == UI_OPEN)
            return 0;
    return UI_FAILED;
}

// --- a pager -----------------------------------------------------------------------------------------

static void resize_pager(void *p, int rows, int cols) { pager_resize(p, rows, cols); }
static bool busy_pager(const void *p) { return pager_busy(p); }
static void step_pager(void *p, uint64_t now_us) { pager_step(p, now_us); }

ui_pager *ui_pager_new(const char *name, const ui_text *text, const char *keys, const int *codes) {
    ui_text t;
    if (!take(&t, sizeof t, text))
        return NULL;
    ui_pager *p = malloc(sizeof *p);
    if (!p)
        return NULL;
    pager_source_t from = { .read = t.read ? t.read : pager_read_mem, .ctx = t.ctx, .size = t.length, .growing = t.growing != 0 };
    if (!pager_init(&p->p, name, from, 0))
        return free(p), errno = ENOMEM, NULL;
    p->on = (ui_screen){ pager_screen(&p->p), resize_pager, busy_pager, step_pager, &p->p };
    p->keys = keys ? keys : "";
    p->codes = codes;
    p->key = 0;
    return p;
}

void ui_pager_free(ui_pager *p) {
    if (!p)
        return;
    pager_free(&p->p);
    free(p);
}

// Is it one of the program's own?
static bool own_key(const ui_pager *p, int key) {
    if (key > 0x20 && key < 0x7f && strchr(p->keys, key))
        return true;
    for (const int *c = p->codes; c && *c; c++)
        if (*c == key)
            return true;
    return false;
}

int ui_pager_key(ui_pager *p, int key) {
    if (key == KEY_RESIZED)
        return UI_NONE;
    int plain = keys_unshift(key);
    if (!pager_asking(&p->p) && !pager_busy(&p->p) && own_key(p, plain)) {
        p->key = plain;
        return UI_KEY;
    }
    return pager_key(&p->p, key) == PAGER_QUIT ? UI_QUIT : UI_NONE;
}

int ui_pager_next(ui_pager *p, int ms) {
    int key = ui_key(&p->on, ms);
    return key == UI_FAILED || key == UI_IDLE ? key : ui_pager_key(p, key);
}

ui_screen *ui_pager_screen(ui_pager *p) { return &p->on; }
int ui_pager_last_key(const ui_pager *p) { return p->key; }
void ui_pager_message(ui_pager *p, const char *text) { pager_message(&p->p, text); }

void ui_pager_grew(ui_pager *p, size_t length) {
    if (p->p.growing)
        pager_grow(&p->p, length);
}
void ui_pager_complete(ui_pager *p) { pager_set_growing(&p->p, false); }

// --- an editor ---------------------------------------------------------------------------------------

static void resize_edit(void *e, int rows, int cols) { editor_resize(e, rows, cols); }

size_t ui_edit_max(void) { return EDITOR_MAX_TEXT; }

ui_edit *ui_edit_new(const char *name, size_t length, size_t limit, char **text) {
    if (!limit || limit > EDITOR_MAX_TEXT)
        limit = EDITOR_MAX_TEXT;
    if (length > limit)
        return errno = EFBIG, NULL;
    ui_edit *e = calloc(1, sizeof *e);
    if (!e)
        return NULL;
    *text = editor_open(&e->e, name, length, limit, true);
    if (!*text)
        return ui_edit_free(e), errno = ENOMEM, NULL;
    e->on = (ui_screen){ .scr = editor_screen(&e->e), .resize = resize_edit, .of = &e->e };
    return e;
}

void ui_edit_start(ui_edit *e) { editor_opened(&e->e); }
void ui_edit_free(ui_edit *e) {
    if (!e)
        return;
    editor_free(&e->e);
    free(e);
}

int ui_edit_key(ui_edit *e, int key) {
    if (key == KEY_RESIZED)
        return UI_NONE;
    editor_action_t did = editor_key(&e->e, key);
    return did == EDITOR_SAVE ? UI_SAVE : did == EDITOR_QUIT ? UI_QUIT : UI_NONE;
}

int ui_edit_next(ui_edit *e, int ms) {
    int key = ui_key(&e->on, ms);
    return key == UI_FAILED || key == UI_IDLE ? key : ui_edit_key(e, key);
}

ui_screen *ui_edit_screen(ui_edit *e) { return &e->on; }
size_t ui_edit_length(const ui_edit *e) { return editor_saved_len(&e->e); }
size_t ui_edit_read(const ui_edit *e, size_t *at, char *out, size_t cap) { return editor_export(&e->e, at, out, cap); }
void ui_edit_saved(ui_edit *e, bool ok, const char *text) {
    if (text)
        editor_saved(&e->e, ok, text);
    else if (ok)
        editor_saved_quietly(&e->e);
}
void ui_edit_message(ui_edit *e, const char *text) { editor_message(&e->e, text); }
void ui_edit_changed(ui_edit *e) { editor_set_modified(&e->e); }
void ui_edit_goto(ui_edit *e, size_t at) { editor_goto(&e->e, at); }
bool ui_edit_modified(const ui_edit *e) { return editor_modified(&e->e); }
bool ui_edit_asking(const ui_edit *e) { return editor_asking(&e->e); }
bool ui_edit_leaving(const ui_edit *e) { return editor_leaving(&e->e); }
bool ui_edit_crlf(const ui_edit *e) { return editor_crlf(&e->e); }

// --- a typed line: the rest is line.c ------------------------------------------------------------------

ui_line *ui_line_new(size_t max) {
    if (!max || max > LINEEDIT_MAX)
        return errno = EINVAL, NULL;
    ui_line *l = malloc(sizeof *l);
    if (l)
        ui_line_init(l, max);
    return l;
}

void ui_line_free(ui_line *l) { free(l); }

// --- a screen of one's own ---------------------------------------------------------------------------

static void begin(void *ctx) {
    own_t *o = ctx;
    if (o->d.begin)
        o->d.begin(o->d.ctx);
}

static size_t render(void *ctx, int r, char *out) {
    own_t *o = ctx;
    return o->d.row(o->d.ctx, r, out, screen_row_start(r, out), (size_t)o->s.cols);
}

static void cursor(void *ctx, int *row, int *col, bool *shown) {
    own_t *o = ctx;
    *row = *col = 1;
    *shown = o->d.cursor && o->d.cursor(o->d.ctx, row, col);
}

static void resize_own(void *s, int rows, int cols) { screen_resize(s, rows, cols); }

ui_screen *ui_screen_new(const ui_drawing *d) {
    ui_drawing known;
    if (!take(&known, sizeof known, d))
        return NULL;
    if (!known.row)
        return errno = EINVAL, NULL;
    own_t *o = malloc(sizeof *o);
    if (!o)
        return NULL;
    memset(&o->s, 0, sizeof o->s);
    o->d = known;
    screen_init(&o->s, begin, render, cursor, o);
    o->on = (ui_screen){ .scr = &o->s, .resize = resize_own, .of = &o->s };
    return &o->on;
}

void ui_screen_free(ui_screen *s) { free(s); }          // the first thing in its block
void ui_screen_changed(ui_screen *s) { screen_changed(s->scr); }

size_t ui_put(char *out, size_t n, const char *s, size_t len) { return screen_put(out, n, s, len); }
size_t ui_put_text(char *out, size_t n, const char *s, size_t cols, size_t *used) { return screen_put_text(out, n, s, cols, used); }
size_t ui_put_line(char *out, size_t n, const char *s, size_t len, size_t from, size_t cols) {
    return screen_text(out, n, (const unsigned char *)s, len, from, cols);
}
size_t ui_char(const char *s, size_t len, size_t col, size_t *cols) {
    unit_t u = screen_unit((const unsigned char *)s, len, col);
    *cols = u.width;
    return u.len;
}
size_t ui_cell(char *out, size_t cap, size_t n, const char *text, size_t width) { return list_cell(out, cap, n, text, width); }
