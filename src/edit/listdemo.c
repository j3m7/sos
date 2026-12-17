// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `listdemo [<rows>]`: the list view (fslist.h, #966) on made-up rows, for trying it on a board
// (tools: scrolling a long list over SSH and on the console, rows changing underneath, views
// opened from a row). Compiled only with -DSOS_TEST_COMMANDS=ON. It is also the short example
// of a list's client: a mail folder in small.
//
// The rows are items with a number that stays theirs (as a message's UID does), three words to
// search for, and a tag. Besides the list's own keys:
//   Enter  the item's details, a list on top of this one (also the right arrow); Enter there
//          opens them once more (to fill the host's stack), d there closes it and deletes the
//          item, q (also the left arrow) just closes it
//   v      the item's text in the pager on top (fspager.h; a file made up on the card): d there
//          closes it and deletes the item, q just closes it; the pager's other keys are its own
//   g, G   the program's, not the list's: a message says so (Home and End go to the first and
//          last row)
//   t      tag or untag the row, and go to the next
//   d      delete the row (also Delete); ;d deletes the tagged rows, after a question
//   Tab    on to the next "unread" (bold) row, round the end
//   a      three new items come in at the top
//   e      a question in the bottom row ("Note: "): the answer comes back as a message
//   w      the file editor on top, on listdemo.txt in the current directory (made if it isn't
//          there); how it ended comes back as the list's message
//   s      a "sync": two new items at the top every 300 ms, ten times, while the list is used
//          (a search goes on over them); Enter waits while it runs, Ctrl-C stops it

#ifndef SOS_TEST_COMMANDS
#error "listdemo.c is a test tool and belongs only in test builds (-DSOS_TEST_COMMANDS=ON)"
#endif

#include "edit/listdemo.h"

#include <stdio.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/edit.h"
#include "edit/fsedit.h"
#include "edit/fslist.h"
#include "edit/fspager.h"
#include "shell/keys.h"
#if SOS_HAVE_FILES
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#endif

#define CTRL(c) ((c) & 0x1f)

#define ROWS_DEF   2000
#define ROWS_MAX   20000
#define ROOM       256                  // items that may come in after the start
#define TAGGED     0x8000u              // in an item's entry, over its number
#define SYNC_US    300000u
#define SYNC_TIMES 10
#define DELETED    1                    // a view on top's result: delete the item
#define TEXT_FILE  "/var/tmp/listdemo-view.txt"
#define TEXT_LINES 120
#define SPLICES    16                   // runs of deleted rows told as such; more: list_changed()
#define ASK_DELETE 1                    // the program's questions
#define ASK_NOTE   2

typedef struct {
    fslist_t *view;
    shell_t *sh;
    size_t n, cap;
    unsigned next;                      // the next new item's number
    unsigned tagged;                    // how many are
    unsigned opened;                    // the item whose details are open, or being deleted
    bool editing;                       // the editor is open on top: its result is not a details one
    int sync_left;
    uint64_t sync_at;
    uint16_t items[];                   // row i's number, with TAGGED
} demo_t;

static const char *const words[] = {
    "alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel", "india", "juliett",
    "kilo", "lima", "caf\xc3\xa9", "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", "Oscar", "papa",
};

static const char *word(unsigned item, unsigned which) {
    uint32_t h = (item + 1u) * 2654435761u;
    return words[(h >> (8 + which * 5)) % (sizeof(words) / sizeof(words[0]))];
}

// --- the rows ------------------------------------------------------------------------------------

static size_t demo_count(void *ctx) {
    return ((demo_t *)ctx)->n;
}

static void demo_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    demo_t *d = ctx;
    (void)cols;
    unsigned item = d->items[i] & ~TAGGED;
    char num[8];
    snprintf(num, sizeof(num), "%05u", item);
    size_t n = list_cell(out, cap, 0, d->items[i] & TAGGED ? "*" : "", 2);
    n = list_cell(out, cap, n, num, 7);
    n = list_cell(out, cap, n, word(item, 0), 9);
    snprintf(out + n, cap - n, "%s %s", word(item, 1), word(item, 2));
}

// Every fourth item is "unread", every tenth "deleted".
static unsigned demo_attr(void *ctx, size_t i) {
    demo_t *d = ctx;
    unsigned item = d->items[i] & ~TAGGED;
    return (item % 4 == 0 ? LIST_BOLD : 0) | (item % 10 == 0 ? LIST_DIM : 0);
}

// The status row's words: the sync while one runs, else how many rows are tagged.
static void show_status(demo_t *d) {
    char text[32] = "";
    if (d->sync_left)
        snprintf(text, sizeof(text), "syncing %d/%d", SYNC_TIMES - d->sync_left, SYNC_TIMES);
    else if (d->tagged)
        snprintf(text, sizeof(text), "%u tagged", d->tagged);
    list_set_status(fslist_list(d->view), text);
}

// Remove the rows `gone` says to, telling the list where (list_spliced(): the cursor follows its
// item, and a search goes on). Runs of rows are told from the last up, so each one's place is
// as the list still has it. Past SPLICES runs, list_changed() with the cursor's item.
static void remove_rows(demo_t *d, bool (*gone)(const demo_t *d, uint16_t entry)) {
    list_t *l = fslist_list(d->view);
    list_splice_t runs[SPLICES];
    size_t nruns = 0, cursor = list_cursor(l), now = LIST_KEEP, kept = 0;
    bool many = false;
    for (size_t i = d->n; i--;) {
        if (!gone(d, d->items[i]))
            continue;
        if (nruns && runs[nruns - 1].at == i + 1) {
            runs[nruns - 1].at = i;
            runs[nruns - 1].removed++;
        } else if (nruns < SPLICES) {
            runs[nruns++] = (list_splice_t){.at = i, .removed = 1};
        } else {
            many = true;
        }
    }
    for (size_t i = 0; i < d->n; i++) {
        if (gone(d, d->items[i])) {
            if (d->items[i] & TAGGED)
                d->tagged--;
            continue;
        }
        if (i == cursor)
            now = kept;
        d->items[kept++] = d->items[i];
    }
    d->n = kept;
    if (many)
        list_changed(l, now);
    else
        list_spliced(l, runs, nruns);
    show_status(d);
}

static bool gone_tagged(const demo_t *d, uint16_t entry) {
    (void)d;
    return entry & TAGGED;
}

static bool gone_opened(const demo_t *d, uint16_t entry) {
    return (entry & ~TAGGED) == d->opened;
}

// `count` new items at the top; the cursor stays on its item. False when there is no room.
static bool arrive(demo_t *d, size_t count) {
    list_t *l = fslist_list(d->view);
    if (d->n + count > d->cap || d->next + count >= TAGGED)
        return false;
    memmove(d->items + count, d->items, d->n * sizeof(d->items[0]));
    for (size_t i = count; i--;)
        d->items[i] = (uint16_t)d->next++;
    d->n += count;
    list_splice_t in = {.at = 0, .added = count};
    list_spliced(l, &in, 1);
    return true;
}

// --- an item's details: a list on top ------------------------------------------------------------

typedef struct {
    unsigned item;
    bool tagged;
    size_t row;                         // where it was when opened
    int depth;
} detail_t;

static const fslist_client_t detail_client;
static const int detail_codes[] = {KEY_LEFT, 0};     // back, as q

static size_t detail_count(void *ctx) {
    (void)ctx;
    return 5;
}

static void detail_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    detail_t *t = ctx;
    switch (i) {
    case 0:
        snprintf(out, cap, "item %05u", t->item);
        break;
    case 1:
        snprintf(out, cap, "words: %s %s %s", word(t->item, 0), word(t->item, 1),
                 word(t->item, 2));
        break;
    case 2:
        snprintf(out, cap, "row %lu when opened, %s", (unsigned long)t->row + 1,
                 t->tagged ? "tagged" : "not tagged");
        break;
    case 3:
        snprintf(out, cap, "view %d of the host's %d, %lu columns", t->depth, FSHOST_DEPTH,
                 (unsigned long)cols);
        break;
    default:
        snprintf(out, cap, "Enter: these details again, on top   d: delete the item   q: back");
        break;
    }
}

static bool open_details(fshost_t *h, unsigned item, bool tagged, size_t row) {
    detail_t *t = heap_zalloc(HEAP_EDIT, sizeof(*t));
    if (!t)
        return false;
    *t = (detail_t){.item = item, .tagged = tagged, .row = row, .depth = fshost_depth(h) + 1};
    list_source_t src = {.count = detail_count, .row = detail_row, .ctx = t};
    char title[24];
    snprintf(title, sizeof(title), "item %05u", item);
    fslist_t *v = fslist_new(&detail_client, t, title, src, "d");
    if (v)
        list_bind(fslist_list(v), detail_codes);
    if (!v || !fslist_show(v, h)) {     // (a full stack: the host has said so)
        fslist_discard(v);
        heap_release(HEAP_EDIT, t);
        return v != NULL;
    }
    return true;
}

static void detail_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    detail_t *t = arg;
    (void)i;
    if (!open_details(h, t->item, t->tagged, t->row))
        list_message(fslist_list(v), "out of memory");
}

static void detail_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    (void)v; (void)arg; (void)i; (void)tagged;
    fshost_close(h, key == 'd' ? DELETED : 0);      // `d`, or the left arrow: back
}

// Details opened from details: a delete goes on down to the list.
static void detail_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    (void)v; (void)arg;
    if (result == DELETED)
        fshost_close(h, DELETED);
}

static void detail_closed(void *arg, bool cancelled) {
    (void)cancelled;
    heap_release(HEAP_EDIT, arg);
}

static const fslist_client_t detail_client = {
    .open = detail_open,
    .key = detail_key,
    .result = detail_result,
    .closed = detail_closed,
};

// --- an item's text: the pager on top ------------------------------------------------------------

#if SOS_HAVE_FILES
// The item's text, made up, in TEXT_FILE: lines enough to scroll. False if it can't be written.
static bool write_text(shell_t *sh, unsigned item) {
    fs_file_t f;
    if (fs_open(&f, files_cred(sh), TEXT_FILE, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) != FS_OK)
        return false;
    bool ok = true;
    for (unsigned line = 0; ok && line < TEXT_LINES; line++) {
        char text[96];
        int n = snprintf(text, sizeof(text), "item %05u, line %03u: %s %s %s\n", item, line + 1,
                         word(item + line, 0), word(item + line, 1), word(item + line, 2));
        size_t put;
        ok = fs_write(&f, text, (size_t)n, &put) == FS_OK && put == (size_t)n;
    }
    return fs_close(&f) == FS_OK && ok;
}

// The pager's keys: d is ours (it deletes the item) where the pager would scroll half a screen.
static bool text_key(fshost_t *h, void *arg, int key) {
    (void)arg;
    if (key != 'd')
        return false;
    fshost_close(h, DELETED);
    return true;
}

// The file is made up for one viewing, and goes with it.
static void text_closed(void *arg, bool cancelled) {
    demo_t *d = arg;
    (void)cancelled;
    fs_remove(files_cred(d->sh), TEXT_FILE);
}

static const fspager_client_t text_client = {
    .key = text_key,
    .closed = text_closed,
};

static void view_text(fshost_t *h, fslist_t *v, demo_t *d, size_t i) {
    list_t *l = fslist_list(v);
    char name[24];
    d->opened = d->items[i] & ~TAGGED;
    snprintf(name, sizeof(name), "item %05u", d->opened);
    if (!sdcard_mounted())
        list_message(l, "no card: the text is a file on it");
    else if (!write_text(d->sh, d->opened))
        list_message(l, "can't write " TEXT_FILE);
    else if (!edit_view_file_show(h, d->sh, TEXT_FILE, name, &text_client, d))
        fs_remove(files_cred(d->sh), TEXT_FILE);    // said by the host
}
#else
static void view_text(fshost_t *h, fslist_t *v, demo_t *d, size_t i) {
    (void)h; (void)d; (void)i;
    list_message(fslist_list(v), "no card in this build: the text is a file on it");
}
#endif

// --- the list ------------------------------------------------------------------------------------

static void demo_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    demo_t *d = arg;
    if (d->sync_left) {                 // a view on top would pause it (fslist.h)
        list_message(fslist_list(v), "syncing: wait, or Ctrl-C stops it");
        return;
    }
    d->opened = d->items[i] & ~TAGGED;
    if (!open_details(h, d->opened, d->items[i] & TAGGED, i))
        list_message(fslist_list(v), "out of memory");
}

static void demo_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    demo_t *d = arg;
    list_t *l = fslist_list(v);
    if (key == 'a') {
        if (!arrive(d, 3))
            list_message(l, "no room for more items");
        return;
    }
    if (key == 's') {
        d->sync_left = SYNC_TIMES;
        d->sync_at = shell_now_us();
        show_status(d);
        return;
    }
    if (key == CTRL('C')) {
        if (d->sync_left) {
            d->sync_left = 0;
            show_status(d);
            list_message(l, "sync stopped");
        }
        return;
    }
    if (key == 'g' || key == 'G') {
        list_message(l, "g and G are the program's here: Home and End go to the ends");
        return;
    }
    if (key == 'w') {
#if SOS_HAVE_FILES
        char why[160];
        d->editing = edit_file_show(h, "listdemo.txt", why, sizeof(why));
        if (!d->editing)
            list_message(l, why);
#else
        list_message(l, "no card in this build: the editor opens a file on it");
#endif
        return;
    }
    if (key == 'e') {
        list_ask(l, ASK_NOTE, "Note: ", NULL, PROMPT_TEXT_MAX);
        return;
    }
    if ((key == 'd' || key == KEY_DELETE) && tagged) {
        char q[48];
        snprintf(q, sizeof(q), "delete %u tagged row%s? (y/n)", d->tagged,
                 d->tagged == 1 ? "" : "s");
        if (!d->tagged)
            list_message(l, "no tagged rows");
        else
            list_choose(l, ASK_DELETE, q, "yn");
        return;
    }
    if (i == LIST_NO_ROW)
        return;
    if (key == KEY_RIGHT) {
        demo_open(h, v, arg, i);
        return;
    }
    if (key == 'v') {
        if (d->sync_left)
            list_message(l, "syncing: wait, or Ctrl-C stops it");
        else
            view_text(h, v, d, i);
        return;
    }
    if (key == '\t') {                  // the next bold row after the cursor, round the end
        for (size_t k = 1; k <= d->n; k++) {
            size_t j = (i + k) % d->n;
            if (demo_attr(d, j) & LIST_BOLD) {
                list_goto(l, j);
                return;
            }
        }
        list_message(l, "no unread rows");
        return;
    }
    if (key == 't') {
        d->items[i] ^= TAGGED;
        if (d->items[i] & TAGGED)
            d->tagged++;
        else
            d->tagged--;
        list_redraw(l);                 // the row shows its tag: no row came or went
        list_goto(l, i + 1);            // on to the next row (clamped on the last)
        show_status(d);
    } else if (key == 'd' || key == KEY_DELETE) {
        d->opened = d->items[i] & ~TAGGED;
        remove_rows(d, gone_opened);
    }
}

static void demo_answer(fshost_t *h, fslist_t *v, void *arg, const list_answer_t *a, size_t i) {
    demo_t *d = arg;
    list_t *l = fslist_list(v);
    (void)h; (void)i;
    if (a->cancelled) {
        list_message(l, "cancelled");
    } else if (a->id == ASK_DELETE) {
        if (a->choice == 'y')
            remove_rows(d, gone_tagged);
    } else if (a->id == ASK_NOTE) {
        char msg[PROMPT_TEXT_MAX + 16];
        snprintf(msg, sizeof(msg), "noted: %s", a->text);
        list_message(l, msg);
    }
}

static uint64_t demo_step(fshost_t *h, fslist_t *v, void *arg) {
    demo_t *d = arg;
    list_t *l = fslist_list(v);
    (void)h;
    if (!d->sync_left)
        return FSHOST_NONE;
    uint64_t now = shell_now_us();
    if (now < d->sync_at)
        return d->sync_at;
    d->sync_at = now + SYNC_US;
    if (!arrive(d, 2)) {
        d->sync_left = 0;
        list_message(l, "sync stopped: no room for more items");
        show_status(d);
        return FSHOST_NONE;
    }
    d->sync_left--;
    show_status(d);
    if (d->sync_left)
        return d->sync_at;
    list_message(l, "sync done: 20 new items");
    return FSHOST_NONE;
}

// A view on top closed: the details, or the pager (their `d`: delete the item).
static void demo_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    demo_t *d = arg;
    (void)h;
    if (d->editing) {                   // the editor's result is FSEDIT_* flags, not a details one
        d->editing = false;
        static const char *const ended[] = {
            "listdemo.txt: closed, nothing changed", "listdemo.txt: saved",
            "listdemo.txt: closed, changes dropped",
            "listdemo.txt: saved, then changed and dropped",
        };
        list_message(fslist_list(v), ended[result & (FSEDIT_SAVED | FSEDIT_DISCARDED)]);
        return;
    }
    if (result != DELETED)
        return;
    char msg[40];
    snprintf(msg, sizeof(msg), "item %05u deleted", d->opened);
    remove_rows(d, gone_opened);
    list_message(fslist_list(v), msg);
}

static void demo_closed(void *arg, bool cancelled) {
    (void)cancelled;
    heap_release(HEAP_EDIT, arg);
}

static const fslist_client_t demo_client = {
    .open = demo_open,
    .key = demo_key,
    .answer = demo_answer,
    .step = demo_step,
    .result = demo_result,
    .closed = demo_closed,
};

void listdemo_command(shell_t *sh, int argc, char **argv) {
    size_t rows = ROWS_DEF;
    if (argc > 1) {
        rows = 0;
        const char *c = argv[1];
        for (; *c >= '0' && *c <= '9' && rows <= ROWS_MAX; c++)
            rows = rows * 10 + (size_t)(*c - '0');
        if (*c || !argv[1][0] || rows > ROWS_MAX || argc > 2) {
            shell_eprintf(sh, "usage: listdemo [<rows>]   0 to %d rows (%d without a number)\n",
                          ROWS_MAX, ROWS_DEF);
            shell_job_failed(sh);
            return;
        }
    }
    if (shell_output_piped(sh)) {
        shell_eprintf(sh, "listdemo: it draws the whole screen: its output can't be piped\n");
        shell_job_failed(sh);
        return;
    }
    fshost_t *h = fshost_new();
    demo_t *d = h ? heap_zalloc(HEAP_EDIT, sizeof(*d) + (rows + ROOM) * sizeof(d->items[0]))
                  : NULL;
    if (d) {
        d->n = rows;
        d->cap = rows + ROOM;
        d->sh = sh;
        d->next = (unsigned)rows + 1;
        for (size_t i = 0; i < rows; i++)
            d->items[i] = (uint16_t)(i + 1);
        list_source_t src = {.count = demo_count, .row = demo_row, .attr = demo_attr, .ctx = d};
        d->view = fslist_new(&demo_client, d, "listdemo", src, "tdasevgGw");
    }
    if (!d || !d->view) {
        shell_eprintf(sh, "listdemo: out of memory\n");
        shell_job_failed(sh);
        if (d)
            heap_release(HEAP_EDIT, d);
        fshost_discard(h);
        return;
    }
    static const int codes[] = {'\t', KEY_RIGHT, KEY_DELETE, CTRL('C'), 0};
    list_bind(fslist_list(d->view), codes);
    list_set_empty(fslist_list(d->view), "no items (a: three new ones come in)");
    fslist_run(d->view, h, sh);
}
