// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The editor as a view of the full-screen host (fsedit.h): keys go to the editor (editor.c), a
// save to the client, and the host sends the screen and owns the terminal side.

#include "edit/fsedit.h"

#include <stdio.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"

#define GROWTH   (32 * 1024)    // typing room past the text as opened
#define MIN_ROOM 1024           // ... and the least of it worth opening with

struct fsedit {
    editor_t ed;
    const fsedit_client_t *client;
    void *arg;
    bool saved;                 // a save went through
    bool cancelled;             // the session went away under it
};

// The view's block back to the heap, zeroed first: it may hold text of its own (the find and
// replace strings, the message line); editor_free() zeroes the text's blocks the same way, and
// the host its own (the save and draw buffer, the row scratch).
static void release(fsedit_t *v) {
    volatile unsigned char *b = (volatile unsigned char *)v;
    for (size_t n = sizeof(*v); n--;)
        *b++ = 0;
    heap_release(HEAP_EDIT, v);
}

static int ended(const fsedit_t *v) {
    return (v->saved ? FSEDIT_SAVED : 0) | (v->ed.modified ? FSEDIT_DISCARDED : 0);
}

// --- the view ----------------------------------------------------------------------------------

static void view_key(fshost_t *h, void *self, int key) {
    fsedit_t *v = self;
    switch (editor_key(&v->ed, key)) {
    case EDITOR_SAVE:
        if (v->client->save)
            v->client->save(h, v, v->arg, h->term.out, sizeof(h->term.out));
        else
            fsedit_saved(v, false, "not saved: this text can't be saved from here");
        break;
    case EDITOR_QUIT:
        fshost_close(h, ended(v));
        break;
    case EDITOR_RESIZE:
        fshost_ask_size(h);
        break;
    case EDITOR_NONE:
        break;
    }
    if (editor_pass_full(&v->ed))
        fshost_pass_full(h);
}

static void view_resize(void *self, int rows, int cols) {
    editor_resize(&((fsedit_t *)self)->ed, rows, cols);
}

static void view_log_waiting(void *self, int n) {
    editor_set_log_waiting(&((fsedit_t *)self)->ed, n);
}

static void view_stop(fshost_t *h, void *self, bool cancel) {
    (void)h;
    ((fsedit_t *)self)->cancelled = cancel;
}

static void view_free(void *self) {
    fsedit_t *v = self;
    const fsedit_client_t *client = v->client;
    void *arg = v->arg;
    int how = ended(v);
    bool cancelled = v->cancelled;
    editor_free(&v->ed);
    release(v);
    if (client->closed)
        client->closed(arg, how, cancelled);
}

// No step: the editor has nothing to do without a key.
static const fsview_ops_t view_ops = {
    .key = view_key,
    .resize = view_resize,
    .log_waiting = view_log_waiting,
    .stop = view_stop,
    .free = view_free,
};

// --- for the client ----------------------------------------------------------------------------

fsedit_t *fsedit_new(const fsedit_client_t *client, void *arg) {
    // SRAM, whatever pool the text is in: small (1.9 KB), read on every key and redraw (the
    // editor's screen state), and it holds what the user searched for, wiped at the end
    // (psram.md §3.3, §3.4).
    fsedit_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*v));
    if (v) {
        v->client = client;
        v->arg = arg;
    }
    return v;
}

// The most text an editor may hold now, up to `top`: what SRAM can spare above its reserve, or,
// for a text that may go to the pool (`bulk`), what the pool's largest free block holds if that
// is more (less the slack heap_bulk_sram() leaves for its header).
static size_t text_limit(size_t top, bool bulk) {
    size_t free = heap_free();
    size_t keep = heap_reserve();                       // more while TLS connections open (#763)
    size_t limit = free > keep ? free - keep : 0;
    if (bulk && heap_pool_ready(HEAP_POOL_PSRAM)) {
        size_t pool = heap_pool_largest_free(HEAP_POOL_PSRAM);
        pool = pool > HEAP_BULK_SLACK ? pool - HEAP_BULK_SLACK : 0;
        if (pool > limit)
            limit = pool;
    }
    return limit > top ? top : limit;
}

char *fsedit_open(fsedit_t *v, const char *name, size_t len, size_t limit, bool bulk,
                  fsedit_why_t *why) {
    size_t max = editor_max_text();
    size_t top = limit && limit < max ? limit : max;
    *why = (fsedit_why_t){.err = FSEDIT_OK, .len = len, .most = top};
    if (len > top) {
        why->err = FSEDIT_TOO_BIG;
        return NULL;
    }
    // The least it opens with: MIN_ROOM to type in, or what is left under the limit.
    size_t need = top - len < MIN_ROOM ? top : len + MIN_ROOM;
    size_t most = text_limit(top, bulk);
    why->most = most;
    if (most < need) {
        why->err = FSEDIT_NO_MEMORY;
        return NULL;
    }
    size_t room = GROWTH;
    if (most - len < room)
        room = most - len;
    char *fill;
    while (!(fill = editor_open(&v->ed, name, len, len + room, bulk)) && room / 2 >= MIN_ROOM)
        room /= 2;                          // fragmented: a smaller block may still be had
    if (!fill) {
        why->err = FSEDIT_NO_BLOCK;
        why->block = len + room;
    }
    return fill;
}

void fsedit_opened(fsedit_t *v) {
    editor_opened(&v->ed);
}

bool fsedit_open_text(fsedit_t *v, const char *name, const char *text, size_t len, size_t limit,
                      fsedit_why_t *why) {
    char *fill = fsedit_open(v, name, len, limit, false, why);
    if (!fill)
        return false;
    if (len)
        memcpy(fill, text, len);
    fsedit_opened(v);
    return true;
}

// A size for a message: whole KB once rounding down loses under a tenth, else bytes.
static const char *size_text(char *buf, size_t cap, size_t n) {
    if (n >= 10 * 1024)
        snprintf(buf, cap, "%lu KB", (unsigned long)(n / 1024));
    else
        snprintf(buf, cap, "%lu bytes", (unsigned long)n);
    return buf;
}

const char *fsedit_why_text(const fsedit_why_t *why, char *out, size_t cap) {
    char a[24], b[24];
    if (cap)
        out[0] = '\0';
    switch (why->err) {
    case FSEDIT_TOO_BIG:
        snprintf(out, cap, "too big to edit (%s, %s at most)", size_text(a, sizeof(a), why->len),
                 size_text(b, sizeof(b), why->most));
        break;
    case FSEDIT_NO_MEMORY:
        snprintf(out, cap, "not enough free memory to edit it (%s, %s free for the editor)",
                 size_text(a, sizeof(a), why->len), size_text(b, sizeof(b), why->most));
        break;
    case FSEDIT_NO_BLOCK:
        snprintf(out, cap, "out of memory: no block of %s free (%s in all); closing an SSH "
                 "session may help", size_text(a, sizeof(a), why->block),
                 size_text(b, sizeof(b), why->most));
        break;
    case FSEDIT_OK:
        snprintf(out, cap, "opened");
        break;
    }
    return out;
}

void fsedit_discard(fsedit_t *v) {
    if (!v)
        return;
    editor_free(&v->ed);
    release(v);
}

void fsedit_run(fsedit_t *v, fshost_t *h, shell_t *sh) {
    fshost_run(h, sh, &view_ops, v, &v->ed.scr, &v->ed.prompt);
}

bool fsedit_show(fsedit_t *v, fshost_t *h) {
    return fshost_open(h, &view_ops, v, &v->ed.scr, &v->ed.prompt);
}

editor_t *fsedit_editor(fsedit_t *v) {
    return &v->ed;
}

void fsedit_saved(fsedit_t *v, bool ok, const char *msg) {
    if (ok)
        v->saved = true;
    editor_saved(&v->ed, ok, msg);
}
