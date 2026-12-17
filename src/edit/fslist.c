// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The list as a view of the full-screen host (fslist.h): keys go to the list (list.c), Enter
// and the program's own keys to the client, and the host sends the screen and owns the
// terminal side.

#include "edit/fslist.h"

#include "core/heap.h"
#include "core/heaptag.h"

struct fslist {
    list_t list;
    const fslist_client_t *client;
    void *arg;
    bool cancelled;             // the session went away under it
};

// The view's block back to the heap, zeroed first: it holds what the user searched for and
// the last row drawn (a message's sender and subject, in the mail reader).
static void release(fslist_t *v) {
    volatile unsigned char *b = (volatile unsigned char *)v;
    for (size_t n = sizeof(*v); n--;)
        *b++ = 0;
    heap_release(HEAP_EDIT, v);
}

// --- the view ----------------------------------------------------------------------------------

static void view_key(fshost_t *h, void *self, int key) {
    fslist_t *v = self;
    switch (list_key(&v->list, key)) {
    case LIST_OPEN:
        if (v->client->open)
            v->client->open(h, v, v->arg, list_cursor(&v->list));
        break;
    case LIST_KEY:
        if (v->client->key)
            v->client->key(h, v, v->arg, list_last_key(&v->list), list_cursor(&v->list),
                           list_for_tagged(&v->list));
        break;
    case LIST_ANSWER:
        if (v->client->answer)
            v->client->answer(h, v, v->arg, list_answer(&v->list), list_cursor(&v->list));
        break;
    case LIST_QUIT:
        fshost_close(h, 0);
        break;
    case LIST_RESIZE:
        fshost_ask_size(h);
        break;
    case LIST_NONE:
        break;
    }
}

// The client's work, then a piece of a search: FSHOST_NOW while one runs.
static uint64_t view_step(fshost_t *h, void *self) {
    fslist_t *v = self;
    int depth = fshost_depth(h);
    uint64_t due = v->client->step ? v->client->step(h, v, v->arg) : FSHOST_NONE;
    // The client closed it, or opened a view on top: not another row read.
    if (h->closing || fshost_depth(h) != depth)
        return due;
    if (list_busy(&v->list)) {
        list_step(&v->list, shell_now_us());
        if (list_busy(&v->list))
            due = FSHOST_NOW;
    }
    return due;
}

static void view_resize(void *self, int rows, int cols) {
    list_resize(&((fslist_t *)self)->list, rows, cols);
}

static void view_log_waiting(void *self, int n) {
    list_set_log_waiting(&((fslist_t *)self)->list, n);
}

static void view_result(fshost_t *h, void *self, int result) {
    fslist_t *v = self;
    if (v->client->result)
        v->client->result(h, v, v->arg, result);
}

static void view_stop(fshost_t *h, void *self, bool cancel) {
    fslist_t *v = self;
    v->cancelled = cancel;
    if (v->client->stop)
        v->client->stop(h, v, v->arg, cancel);
}

static void view_free(void *self) {
    fslist_t *v = self;
    const fslist_client_t *client = v->client;
    void *arg = v->arg;
    bool cancelled = v->cancelled;
    release(v);
    if (client->closed)
        client->closed(arg, cancelled);
}

static const fsview_ops_t view_ops = {
    .key = view_key,
    .step = view_step,
    .resize = view_resize,
    .log_waiting = view_log_waiting,
    .result = view_result,
    .stop = view_stop,
    .free = view_free,
};

// --- for the client ----------------------------------------------------------------------------

fslist_t *fslist_new(const fslist_client_t *client, void *arg, const char *title,
                     list_source_t src, const char *keys) {
    // Internal RAM: keys are handled out of it and rows drawn through it.
    fslist_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*v));
    if (v) {
        v->client = client;
        v->arg = arg;
        list_init(&v->list, title, src, keys);
    }
    return v;
}

void fslist_discard(fslist_t *v) {
    if (v)
        release(v);
}

void fslist_run(fslist_t *v, fshost_t *h, shell_t *sh) {
    fshost_run(h, sh, &view_ops, v, &v->list.scr, &v->list.prompt);
}

bool fslist_show(fslist_t *v, fshost_t *h) {
    return fshost_open(h, &view_ops, v, &v->list.scr, &v->list.prompt);
}

list_t *fslist_list(fslist_t *v) {
    return &v->list;
}
