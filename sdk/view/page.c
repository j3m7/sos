// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See page.h.

#include <stdio.h>

#include "page.h"
#include "view.h"

int list_next(list_t *l, int ms) {
    int key = list_busy(l) ? view_key_stop(list_screen(l)) : view_key(list_screen(l), ms);
    if (key == VIEW_FAILED)
        return VIEW_FAILED;
    if (key == KEY_RESIZED) {
        list_resize(l, view_rows(), view_cols());
    } else if (key != KEYS_NONE) {
        return (int)list_key(l, key);
    } else if (list_busy(l)) {
        list_step(l, view_now_us());
    } else {
        return LIST_IDLE;
    }
    return LIST_NONE;
}

static const char *const *page_row;
static size_t page_rows;

static size_t count(void *ctx) { return (void)ctx, page_rows; }
static void text(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    snprintf(out, cap, "%s", page_row[i]);
}

int ui_page(const char *title, const char *const *row, size_t n) {
    static list_t page;
    static const int back[] = { KEY_LEFT, 0 };
    page_row = row;
    page_rows = n;
    list_init(&page, title, (list_source_t){ .count = count, .row = text }, "h?");
    list_bind(&page, back);
    for (;;) {
        int did = list_next(&page, -1);
        if (did == VIEW_FAILED)
            return VIEW_FAILED;
        if (did == LIST_QUIT || did == LIST_KEY || did == LIST_OPEN)
            return 0;
    }
}
