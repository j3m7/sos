// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ui-calls sizes | own | ask | askpoll: the calls of libscreen.h that ui.c has no use for. views.sh runs it.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libscreen.h"

static size_t reads_up_to(void *ctx, size_t off, char *out, size_t n) {
    size_t *to = ctx;
    memset(out, 'a', n);
    *to = off + n > *to ? off + n : *to;
    return n;
}

#define CHECK(what) do { if (!(what)) return printf("line %d: %s (errno %d)\n", __LINE__, #what, errno), 1; } while (0)

// --- structures of other sizes, and what is refused ------------------------------------------------------

static size_t three(void *ctx) { return (void)ctx, 3; }
static void nothing(void *ctx, size_t i, char *out, size_t cap, size_t cols) { (void)ctx, (void)i, (void)cols, (void)cap, out[0] = 0; }
static size_t no_row(void *ctx, int r, char *out, size_t n, size_t cols) { (void)ctx, (void)r, (void)out, (void)cols; return n; }

static int sizes(void) {
    // A program of later days, whose structure has more: fine as long as that is zero.
    struct { ui_rows r; void *more[2]; } later = { { .size = sizeof later, .count = three, .row = nothing }, { NULL, NULL } };
    ui_list *a = ui_list_new("a", &later.r, NULL, NULL);
    CHECK(a && ui_list_cursor(a) == 0);
    later.more[1] = &later;
    errno = 0;
    CHECK(!ui_list_new("b", &later.r, NULL, NULL) && errno == ENOSYS);
    // One of earlier days: what is behind its end isn't looked at.
    ui_rows r = { .size = offsetof(ui_rows, attr), .count = three, .row = nothing, .attr = (unsigned (*)(void *, size_t))1 };
    ui_list *b = ui_list_new("b", &r, NULL, NULL);
    CHECK(b && b != a);
    r.size = 0;
    CHECK(!ui_list_new("c", &r, NULL, NULL) && errno == EINVAL);
    r.size = offsetof(ui_rows, row);            // without what it can't do without
    CHECK(!ui_list_new("c", &r, NULL, NULL) && errno == EINVAL);
    // Two lists know nothing of each other.
    ui_list_goto(a, 2);
    ui_list_goto(b, 99);
    ui_list_goto(a, 1);
    CHECK(ui_list_cursor(a) == 1 && ui_list_cursor(b) == 2);
    CHECK(ui_list_ask(a, 7, "Name: ", "ann", 10) && !ui_list_ask(a, 8, "Name: ", "", 10) && ui_list_choose(b, 9, "sure? (y/n)", "yn"));
    CHECK(ui_list_key(a, 'e') == UI_NONE && ui_list_key(a, '\r') == UI_ANSWER);
    const ui_answer *said = ui_list_answer(a);
    CHECK(said->id == 7 && !said->cancelled && !strcmp(said->text, "anne"));
    CHECK(ui_list_key(b, 'x') == UI_NONE && ui_list_key(b, 'Y') == UI_ANSWER);
    said = ui_list_answer(b);
    CHECK(said->id == 9 && said->choice == 'y' && !said->text);
    CHECK(ui_list_choose(b, 10, "sure? (y/n)", "yn") && ui_list_key(b, 7) == UI_ANSWER && ui_list_answer(b)->cancelled);
    CHECK(ui_list_key(a, UI_KEY_RESIZED) == UI_NONE && ui_list_key(a, 'q') == UI_QUIT);
    ui_list_free(a);
    ui_list_free(b);
    ui_list_free(NULL);

    ui_text t = { .size = sizeof t, .length = 3, .ctx = "a\nb" };
    ui_pager *p = ui_pager_new("p", &t, "x", (const int[]){ UI_KEY_LEFT, 0 });
    CHECK(p && ui_pager_key(p, 'x') == UI_KEY && ui_pager_last_key(p) == 'x' && ui_pager_key(p, UI_KEY_LEFT) == UI_KEY);
    CHECK(ui_pager_key(p, '/') == UI_NONE && ui_pager_key(p, 'x') == UI_NONE);          // the search's now
    CHECK(ui_pager_key(p, 7) == UI_NONE && ui_pager_key(p, 'x') == UI_KEY && ui_pager_key(p, 'q') == UI_QUIT);
    ui_pager_free(p);
    // A search reads all there is: only a text that grows has more of it later.
    static size_t read_to;
    ui_text g = { .size = sizeof g, .length = 1, .read = reads_up_to, .ctx = &read_to };
    for (g.growing = 0; g.growing < 2; g.growing++) {
        CHECK((p = ui_pager_new("p", &g, NULL, NULL)) != NULL);
        read_to = 0;
        CHECK(ui_pager_key(p, '/') == UI_NONE && ui_pager_key(p, 'x') == UI_NONE && ui_pager_key(p, '\r') == UI_NONE && read_to == 1);
        ui_pager_grew(p, 3);
        ui_pager_grew(p, 2);                    // no smaller again
        read_to = 0;
        CHECK(ui_pager_key(p, '/') == UI_NONE && ui_pager_key(p, 'x') == UI_NONE && ui_pager_key(p, '\r') == UI_NONE);
        CHECK(g.growing ? read_to == 3 : read_to <= 1);          // what it has already isn't read again
        ui_pager_complete(p);
        ui_pager_grew(p, 5);                    // nothing comes any more
        read_to = 0;
        CHECK(ui_pager_key(p, '/') == UI_NONE && ui_pager_key(p, 'x') == UI_NONE && ui_pager_key(p, '\r') == UI_NONE);
        CHECK(read_to <= (g.growing ? 3 : 1));
        ui_pager_free(p);
    }
    struct { ui_text t; int later; } newer = { { .size = sizeof newer, .length = 3, .ctx = "a\nb" }, 0 };
    CHECK((p = ui_pager_new("p", &newer.t, NULL, NULL)) != NULL);
    ui_pager_free(p);
    newer.later = 1;
    CHECK(!ui_pager_new("p", &newer.t, NULL, NULL) && errno == ENOSYS);

    char *to;
    CHECK(!ui_edit_new("e", ui_edit_max() + 1, 0, &to) && errno == EFBIG);
    CHECK(!ui_edit_new("e", 11, 10, &to) && errno == EFBIG);
    ui_edit *e = ui_edit_new("e", 4, 6, &to);
    CHECK(e);
    memcpy(to, "a\r\nb", 4);
    ui_edit_start(e);
    CHECK(ui_edit_crlf(e) && !ui_edit_modified(e) && ui_edit_length(e) == 4);
    CHECK(ui_edit_key(e, 'x') == UI_NONE && ui_edit_modified(e) && ui_edit_length(e) == 5);
    char saved[16];
    size_t at = 0, n = ui_edit_read(e, &at, saved, sizeof saved);
    CHECK(n == 5 && !memcmp(saved, "xa\r\nb", 5) && !ui_edit_read(e, &at, saved, sizeof saved));
    CHECK(ui_edit_key(e, 17) == UI_NONE && ui_edit_leaving(e) && ui_edit_key(e, 15) == UI_SAVE);
    ui_edit_saved(e, false, "no room");
    CHECK(ui_edit_modified(e));
    ui_edit_saved(e, true, NULL);
    CHECK(!ui_edit_modified(e) && ui_edit_key(e, 17) == UI_QUIT);
    ui_edit_free(e);

    CHECK(!ui_line_new(0) && errno == EINVAL);
    CHECK(!ui_line_new(1025) && errno == EINVAL);
    ui_line *l = ui_line_new(3);
    char typed[4];
    CHECK(l && ui_line_empty(l) && ui_line_key(l, 'a') && ui_line_key(l, 0xc3) && ui_line_key(l, 0xa9) && ui_line_text(l, typed) && !strcmp(typed, "a\xc3\xa9"));
    CHECK(ui_line_key(l, 'b') && !ui_line_text(l, typed) && !ui_line_key(l, '\r'));
    ui_line_clear(l);
    CHECK(ui_line_empty(l) && ui_line_text(l, typed));
    ui_line_free(l);

    ui_drawing d = { .size = sizeof d };
    CHECK(!ui_screen_new(&d) && errno == EINVAL);
    d.row = no_row;
    ui_screen *s = ui_screen_new(&d);
    CHECK(s && ui_screen_rows(s) == 24 && ui_screen_cols(s) == 80);
    ui_screen_free(s);

    // Without memory: NULL, and what was there before goes on.
    void *kept[64];
    int k = 0;
    for (size_t size = 131072; size >= 256; size /= 2)
        while (k < 64 && (kept[k] = malloc(size)))
            k++;
    errno = 0;
    r = (ui_rows){ .size = sizeof r, .count = three, .row = nothing };
    CHECK(k < 64 && !ui_list_new("n", &r, NULL, NULL) && errno == ENOMEM);
    errno = 0;
    CHECK(!ui_pager_new("n", &t, NULL, NULL) && errno == ENOMEM);
    errno = 0;
    CHECK(!ui_edit_new("n", 1, 0, &to) && errno == ENOMEM);
    while (k)
        free(kept[--k]);
    a = ui_list_new("a", &r, NULL, NULL);
    CHECK(a);
    ui_list_free(a);
    return puts("sizes: as they should be"), 0;
}

// --- a screen of one's own -------------------------------------------------------------------------------

static ui_screen *own;
static ui_line *line;
static int typed;

static size_t draw(void *ctx, int r, char *out, size_t n, size_t cols) {
    (void)ctx;
    int rows = ui_screen_rows(own);
    char right[40];
    if (r == rows - 1)
        return ui_line_row(line, "> ", out, n, cols);
    if (r == rows - 2) {
        snprintf(right, sizeof right, "%d x %d, %d typed ", (int)cols, rows, typed);
        return ui_status_row(out, n, cols, " own", right);
    }
    if (r == rows - 3) {
        static const char s[] = "\xe6\xbc\xa2 is two wide";
        size_t width, len = ui_char(s, sizeof s - 1, 0, &width);
        return ui_put_text(out, len == 3 && width == 2 ? ui_put(out, n, s, len) : n, s + 3, cols - width, NULL);
    }
    return n;
}

static bool cursor(void *ctx, int *row, int *col) {
    (void)ctx;
    *row = ui_screen_rows(own);
    *col = ui_line_cursor(line, "> ", (size_t)ui_screen_cols(own));
    return true;
}

static int own_screen(void) {
    ui_drawing d = { .size = sizeof d, .row = draw, .cursor = cursor };
    own = ui_screen_new(&d);
    line = ui_line_new(100);
    if (!own || !line || ui_open() < 0)
        return perror("own"), 1;
    ui_ctrl_c_ends();
    int key;
    while ((key = ui_key(own, -1)) != UI_FAILED) {
        if (key == '\r') {
            typed++;
            ui_line_clear(line);
        } else if (key != UI_KEY_RESIZED) {
            ui_line_key(line, key);
        }
        ui_screen_changed(own);
    }
    ui_close();
    return ui_interrupted() ? 130 : 1;
}

// --- a program that looks at the keys itself -----------------------------------------------------------------

static size_t many(void *ctx) { return (void)ctx, 5000; }
static void number(void *ctx, size_t i, char *out, size_t cap, size_t cols) { (void)ctx, (void)cols, snprintf(out, cap, "%d", (int)i + 1); }

// With `poll` it never waits in ui_key() while something else could come, as a program with a connection.
static int ask(bool poll) {
    int forgotten = 0, own_one = 0;
    ui_rows r = { .size = sizeof r, .count = many, .row = number };
    ui_list *l = ui_list_new("keys", &r, "Q", NULL);
    if (!l || ui_open() < 0)
        return perror("ask"), 1;
    int key, steps = 0;
    bool waits = false;             // it was told that nothing is left to do: what comes at once now was forgotten
    for (;;) {
        bool busy = ui_screen_busy(ui_list_screen(l));
        key = ui_key(ui_list_screen(l), poll && (busy || waits) ? 0 : -1);
        if (key == UI_IDLE) {
            steps += busy;
            waits = poll && busy && !ui_screen_busy(ui_list_screen(l));
            continue;
        }
        if (waits && key != UI_FAILED)
            forgotten = key;
        waits = false;
        int did = key == UI_FAILED ? UI_QUIT : ui_list_key(l, key);
        if (did == UI_KEY)
            own_one = ui_list_last_key(l);
        if (did == UI_QUIT)
            break;
    }
    ui_close();
    if (forgotten)
        return printf("key %d was left behind\n", forgotten), 1;
    if (own_one)
        printf("own key %c\n", own_one);
    return printf("row %d, %s\n", (int)ui_list_cursor(l) + 1, steps ? "in steps" : "at once"), key == UI_FAILED;
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0] == 'a')
        return ask(!strcmp(argv[1], "askpoll"));
    return argc > 1 && !strcmp(argv[1], "own") ? own_screen() : sizes();
}
