// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The loop around a list, and the page of fixed text, of libscreen.h.

#include <stdio.h>

#include "libscreen.h"
#include "view.h"

int ui_list_next(list_t *l, bool idle) {
    int key = view_key(list_screen(l), idle || list_busy(l) ? 0 : -1);
    if (key == VIEW_FAILED)
        return VIEW_FAILED;
    if (key == KEY_RESIZED) {
        list_resize(l, view_rows(), view_cols());
    } else if (key != KEYS_NONE) {
        return (int)list_key(l, key);
    } else if (list_busy(l)) {
        list_step(l, view_now_us());
    } else {
        return UI_IDLE;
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
        int did = ui_list_next(&page, false);
        if (did == VIEW_FAILED)
            return VIEW_FAILED;
        if (did == LIST_QUIT || did == LIST_KEY || did == LIST_OPEN)
            return 0;
    }
}
