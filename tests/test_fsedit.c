// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The editor as a view of the full-screen host (src/edit/fsedit.c, #965), opened by a program on
// text of its own: the save callback (the text handed back, a save that fails), how it says it
// ended, the caller's limit, how much memory the text gets, and the editor over another view.
// The editor (editor.c) and the host (fshost.c) are real; the terminal side (fsterm.c) does
// nothing. `edit`, the file client, has its own tests (test_edit_cmd.c).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/editor.h"
#include "edit/fsedit.h"
#include "edit/fshost.h"
#include "edit/fsterm.h"
#include "shell/keys.h"
#include "test.h"

// --- the rest of the board ---------------------------------------------------------------------

static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}

void fsterm_enter(shell_t *sh, fsterm_t *t) { (void)sh; (void)t; }
void fsterm_ask_size(fsterm_t *t) { (void)t; }
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    (void)sh; (void)t; (void)scr; (void)key;
    return false;
}
bool fsterm_resized(fsterm_t *t, int key) { (void)t; (void)key; return false; }
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t; (void)key; (void)rows; (void)cols;
    return false;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t; (void)log_waiting;
    return false;
}
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) { (void)sh; (void)t; (void)scr; }
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }
uint64_t shell_now_us(void) { return 0; }
void shell_job_wait_until(shell_t *sh, uint64_t at_us) { (void)sh; (void)at_us; }
void shell_eprintf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_job_failed(shell_t *sh) { (void)sh; }

// The heap: what is free is the test's to say, and so is the biggest block to be had
// (heap_alloc_in() wrapped at link time, tests/CMakeLists.txt: the editor's text asks there).
#define PLENTY ((size_t)512 * 1024)
static size_t heap_spare = PLENTY;
size_t heap_free(void) { return heap_spare; }
static size_t block_max;                    // 0: any size
void *__real_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (block_max && n > block_max)
        return NULL;
    return __real_heap_alloc_in(tag, cls, n);
}
// The view's own block can be refused too (heap_zalloc_in() wrapped; the host's comes from it as
// well, so the test says when).
static bool no_small_block;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_small_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}
// What heap_reclaim() (heaptag.c) asks to give memory back: the directory tables on the board.
static size_t reclaim_gives;
static int reclaims;
void dirtable_reclaim(void);
void dirtable_reclaim(void) {
    reclaims++;
    heap_spare += reclaim_gives;
    reclaim_gives = 0;
}
// Blocks given back (heap_release() wrapped the same way): how many still held `release_mark`,
// and how many there were.
static const char *release_mark;
static int released_marked, released;
void __real_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p) {
    if (p)
        released++;
    if (p && release_mark) {
        size_t n = malloc_usable_size(p), m = strlen(release_mark);
        for (size_t i = 0; i + m <= n; i++)
            if (!memcmp((char *)p + i, release_mark, m)) {
                released_marked++;
                break;
            }
    }
    __real_heap_release(tag, p);
}

// --- a program with text of its own: a draft ---------------------------------------------------

typedef struct {
    char stored[16384];                     // where its saves go
    size_t stored_len;
    int saves, pieces;
    size_t piece_cap;                       // the buffer the save was lent
    bool fail;                              // the next saves fail
    int closed, ended;
    bool cancelled;
} draft_t;

static draft_t draft;
static char events[64];                     // "closed" and "result", in order

static void draft_save(fshost_t *h, fsedit_t *v, void *arg, char *buf, size_t cap) {
    (void)h;
    draft_t *d = arg;
    d->saves++;
    d->piece_cap = cap;
    if (d->fail) {
        fsedit_saved(v, false, "not saved: the drafts folder is full");
        return;
    }
    size_t pos = 0, n;
    d->stored_len = 0;
    d->pieces = 0;
    while ((n = editor_export(fsedit_editor(v), &pos, buf, cap)) > 0) {
        memcpy(d->stored + d->stored_len, buf, n);
        d->stored_len += n;
        d->pieces++;
    }
    fsedit_saved(v, true, "draft saved");
}

static void draft_closed(void *arg, int ended, bool cancelled) {
    draft_t *d = arg;
    d->closed++;
    d->ended = ended;
    d->cancelled = cancelled;
    strcat(events, "closed ");
}

static const fsedit_client_t draft_client = {.save = draft_save, .closed = draft_closed};

// --- helpers -----------------------------------------------------------------------------------

#define CTRL_F 0x06
#define CTRL_Q 0x11
#define CTRL_S 0x13

static shell_t sh;
static fsedit_t *view;                      // the editor under test, while it is open

static void reset(void) {
    memset(&sh, 0, sizeof(sh));
    memset(&draft, 0, sizeof(draft));
    events[0] = '\0';
    job = NULL;
    view = NULL;
    heap_spare = PLENTY;
    block_max = 0;
    no_small_block = false;
    reclaim_gives = 0;
    reclaims = 0;
    release_mark = NULL;
    released_marked = released = 0;
}

// The editor on `text` as a command's first view; false if it didn't open (`why` says).
static fsedit_why_t why;
static bool open_first(const char *text, size_t len, size_t limit) {
    fshost_t *h = fshost_new();
    view = fsedit_new(&draft_client, &draft);
    CHECK(h && view);
    if (!fsedit_open_text(view, "draft", text, len, limit, &why)) {
        fsedit_discard(view);
        fshost_discard(h);
        view = NULL;
        return false;
    }
    fsedit_run(view, h, &sh);
    return job != NULL;
}

static bool open_str(const char *text) {
    return open_first(text, strlen(text), 0);
}

// A key, then a pass of the job; false once the job has ended.
static bool running = true;
static void key(int k) {
    job_key(&sh, k, job_arg);
    running = job(&sh, job_arg, false);
}

static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
}

static const char *message(void) {
    return fsedit_editor(view)->prompt.msg;
}

static const char *why_words(void) {
    static char words[160];
    return fsedit_why_text(&why, words, sizeof(words));
}

// --- tests -------------------------------------------------------------------------------------

TEST(a_save_hands_the_text_to_the_program) {
    reset();
    CHECK(open_str("Dear all,\n"));
    type("PS ");
    key(CTRL_S);
    CHECK_EQ(draft.saves, 1);
    CHECK_EQ(draft.stored_len, strlen("PS Dear all,\n"));
    CHECK(!memcmp(draft.stored, "PS Dear all,\n", draft.stored_len));
    CHECK(!strcmp(message(), "draft saved"));
    CHECK(!fsedit_editor(view)->modified);
    CHECK(running);
    key(CTRL_Q);                            // nothing unsaved: it closes at once
    CHECK(!running);
    CHECK_EQ(draft.closed, 1);
    CHECK_EQ(draft.ended, FSEDIT_SAVED);
    CHECK(!draft.cancelled);
}

// A text bigger than the buffer the save is lent comes in pieces, whole.
TEST(a_long_text_is_exported_in_pieces) {
    reset();
    static char text[6000];
    for (size_t i = 0; i < sizeof(text); i++)
        text[i] = i % 61 == 60 ? '\n' : (char)('a' + i % 26);
    CHECK(open_first(text, sizeof(text), 0));
    key('!');
    key(CTRL_S);
    CHECK(draft.piece_cap > 0 && draft.piece_cap < sizeof(text));
    CHECK(draft.pieces > 1);
    CHECK_EQ(draft.stored_len, sizeof(text) + 1);
    CHECK(draft.stored[0] == '!' && !memcmp(draft.stored + 1, text, sizeof(text)));
    key(CTRL_Q);
    CHECK(!running);
}

TEST(a_failed_save_leaves_the_text_unsaved) {
    reset();
    CHECK(open_str("one\n"));
    key('x');
    draft.fail = true;
    key(CTRL_S);
    CHECK_EQ(draft.saves, 1);
    CHECK(!strcmp(message(), "not saved: the drafts folder is full"));
    CHECK(fsedit_editor(view)->modified);
    key(CTRL_Q);                            // unsaved: it asks first
    CHECK(running);
    CHECK(strstr(message(), "unsaved changes") != NULL);
    CHECK_EQ(draft.closed, 0);
    key(CTRL_Q);
    CHECK(!running);
    CHECK_EQ(draft.closed, 1);
    CHECK_EQ(draft.ended, FSEDIT_DISCARDED);
    CHECK_EQ(draft.stored_len, 0);
}

TEST(closing_with_nothing_changed_says_so) {
    reset();
    CHECK(open_str("one\n"));
    key(KEY_DOWN);
    key(CTRL_Q);
    CHECK(!running);
    CHECK_EQ(draft.closed, 1);
    CHECK_EQ(draft.ended, 0);
    CHECK_EQ(draft.saves, 0);
}

// Saved once, changed again, then left without saving: both are said, so the program knows its
// stored text is not the last the user saw.
TEST(saved_then_changed_then_dropped_is_both) {
    reset();
    CHECK(open_str("one\n"));
    key('a');
    key(CTRL_S);
    key('b');
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK(!running);
    CHECK_EQ(draft.ended, FSEDIT_SAVED | FSEDIT_DISCARDED);
    CHECK(!memcmp(draft.stored, "aone\n", 5) && draft.stored_len == 5);
}

// A save that fails after one that worked: still saved once.
TEST(a_later_failed_save_does_not_unsay_the_first) {
    reset();
    CHECK(open_str("one\n"));
    key('a');
    key(CTRL_S);
    key('b');
    draft.fail = true;
    key(CTRL_S);
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK(!running);
    CHECK_EQ(draft.ended, FSEDIT_SAVED | FSEDIT_DISCARDED);
}

TEST(the_session_going_away_closes_it_cancelled) {
    reset();
    CHECK(open_str("one\n"));
    key('a');
    CHECK(!job(&sh, job_arg, true));        // the job's cancel
    CHECK_EQ(draft.closed, 1);
    CHECK(draft.cancelled);
    CHECK_EQ(draft.ended, FSEDIT_DISCARDED);
    CHECK_EQ(draft.saves, 0);
}

TEST(the_callers_limit_is_the_most_text) {
    reset();
    static char text[5000];
    memset(text, 'q', sizeof(text));
    CHECK(!open_first(text, 5000, 4096));               // over it: refused
    CHECK_EQ(why.err, FSEDIT_TOO_BIG);
    CHECK(!strcmp(why_words(), "too big to edit (5000 bytes, 4096 bytes at most)"));
    CHECK_EQ(draft.closed, 0);                          // never shown: not "closed"

    CHECK(open_first(text, 2000, 4096));
    CHECK_EQ(fsedit_editor(view)->limit, 4096);
    for (int i = 0; i < 2200; i++)                      // typing stops at the limit
        key('z');
    CHECK_EQ(editor_len(fsedit_editor(view)), 4096);
    CHECK(strstr(message(), "can't grow past") != NULL);
    key(CTRL_S);
    CHECK_EQ(draft.stored_len, 4096);
    key(CTRL_Q);
    CHECK(!running);

    CHECK(open_first(text, 4000, 4096));                // under 1 KB left: opens with what is left
    CHECK_EQ(fsedit_editor(view)->limit, 4096);
    key(CTRL_Q);
    CHECK(!running);
    CHECK(open_first(text, 4096, 4096));                // none left: still opens, to read or cut
    key('z');
    CHECK_EQ(editor_len(fsedit_editor(view)), 4096);
    CHECK(!job(&sh, job_arg, true));
}

// Without a limit of the caller's, the editor's own: EDITOR_MAX_TEXT.
TEST(the_editors_own_limit_without_one) {
    reset();
    static char text[EDITOR_MAX_TEXT + 1];
    memset(text, 'q', sizeof(text));
    CHECK(!open_first(text, EDITOR_MAX_TEXT + 1, 0));
    CHECK_EQ(why.err, FSEDIT_TOO_BIG);
    CHECK(!strcmp(why_words(), "too big to edit (128 KB, 128 KB at most)"));
    CHECK(!open_first(text, EDITOR_MAX_TEXT + 1, 2 * EDITOR_MAX_TEXT));     // a limit over it
    CHECK_EQ(why.err, FSEDIT_TOO_BIG);
    CHECK(open_first(text, EDITOR_MAX_TEXT - 100, 0));  // 100 bytes of room under it
    CHECK_EQ(fsedit_editor(view)->limit, EDITOR_MAX_TEXT);
    CHECK(!job(&sh, job_arg, true));
}

// The text gets 32 KB of typing room when the heap has it to spare past its reserve, less when
// it has less, and at least 1 KB.
TEST(the_room_follows_what_the_heap_can_spare) {
    reset();
    const char *t = "short\n";
    CHECK(open_str(t));
    CHECK_EQ(fsedit_editor(view)->limit, strlen(t) + 32 * 1024);
    CHECK(!job(&sh, job_arg, true));

    heap_spare = heap_reserve() + 5000;                 // 5000 bytes past the reserve
    CHECK(open_str(t));
    CHECK_EQ(fsedit_editor(view)->limit, 5000);
    CHECK(!job(&sh, job_arg, true));

    heap_spare = heap_reserve() + 1000;                 // not the least room
    CHECK(!open_str(t));
    CHECK_EQ(why.err, FSEDIT_NO_MEMORY);
    CHECK(!strcmp(why_words(),
                  "not enough free memory to edit it (6 bytes, 1000 bytes free for the editor)"));
    heap_spare = heap_reserve() / 2;                    // inside the reserve: nothing to spare
    CHECK(!open_str(t));
    CHECK_EQ(why.err, FSEDIT_NO_MEMORY);
    CHECK_EQ(why.most, 0);
}

// Short of the least room, the directory tables are asked for their memory first (#1008); with
// enough to open, they are left alone.
TEST(memory_others_can_give_back_is_asked_for_before_refusing) {
    reset();
    const char *t = "short\n";
    CHECK(open_str(t));
    CHECK_EQ(reclaims, 0);
    CHECK(!job(&sh, job_arg, true));

    heap_spare = heap_reserve() + 500;
    reclaim_gives = 5000;
    CHECK(open_str(t));
    CHECK_EQ(reclaims, 1);
    CHECK_EQ(fsedit_editor(view)->limit, 5500);
    CHECK(!job(&sh, job_arg, true));

    heap_spare = heap_reserve() + 500;                  // and nothing comes back: refused, with
    CHECK(!open_str(t));                                // what there is after asking
    CHECK_EQ(reclaims, 2);
    CHECK_EQ(why.err, FSEDIT_NO_MEMORY);
    CHECK_EQ(why.most, 500);
}

// A fragmented heap: no block of the full size, so the room is halved until one is had, or
// until 1 KB of room can't be had either.
TEST(the_room_is_halved_when_no_block_that_size_is_free) {
    reset();
    static char text[100];
    memset(text, 'q', sizeof(text));
    block_max = 10000;                                  // 100 + 32768 and + 16384 don't fit
    CHECK(open_first(text, sizeof(text), 0));
    CHECK_EQ(fsedit_editor(view)->limit, 100 + 8192);
    CHECK(!job(&sh, job_arg, true));

    block_max = 500;
    CHECK(!open_first(text, sizeof(text), 0));
    CHECK_EQ(why.err, FSEDIT_NO_BLOCK);
    CHECK_EQ(why.block, 100 + 1024);
    CHECK(!strcmp(why_words(), "out of memory: no block of 1124 bytes free (128 KB in all); "
                               "closing an SSH session may help"));
    block_max = 0;
}

// What the editor held of the text goes back to the heap zeroed: the text, the view's own block
// (the search text is in it), the host's buffers the save went through.
TEST(nothing_of_the_text_is_left_in_what_is_given_back) {
    reset();
    CHECK(open_str("line one\nTextMark-7731 here\nline three\n"));
    release_mark = "TextMark-7731";
    key(CTRL_F);
    type("TextMark-7731");
    key('\r');
    CHECK(strstr(message(), "not found") == NULL);
    key('x');
    key(CTRL_S);
    CHECK(!strcmp(message(), "draft saved"));
    key(CTRL_Q);
    CHECK(!running);
    CHECK(released >= 3);                               // the text, the view, the host
    CHECK_EQ(released_marked, 0);

    reset();                                            // and a view never shown
    release_mark = "TextMark-7731";
    fsedit_t *v = fsedit_new(&draft_client, &draft);
    const char *t = "TextMark-7731\n";
    CHECK(v && fsedit_open_text(v, "draft", t, strlen(t), 0, &why));
    fsedit_discard(v);
    CHECK_EQ(released, 2);
    CHECK_EQ(released_marked, 0);
    CHECK_EQ(draft.closed, 0);
    fsedit_discard(NULL);                               // ignored
    release_mark = NULL;
}

// A view refused its text can be given other text: nothing is left over from the first try.
TEST(a_refused_view_opens_on_other_text) {
    reset();
    static char big[5000];
    memset(big, 'q', sizeof(big));
    fshost_t *h = fshost_new();
    view = fsedit_new(&draft_client, &draft);
    CHECK(h && view);
    CHECK(!fsedit_open_text(view, "draft", big, sizeof(big), 4096, &why));
    CHECK_EQ(why.err, FSEDIT_TOO_BIG);
    block_max = 500;
    CHECK(!fsedit_open_text(view, "draft", big, 100, 4096, &why));
    CHECK_EQ(why.err, FSEDIT_NO_BLOCK);
    block_max = 0;
    CHECK(fsedit_open_text(view, "draft", "ok\n", 3, 4096, &why));
    CHECK_EQ(why.err, FSEDIT_OK);
    fsedit_run(view, h, &sh);
    key('!');
    key(CTRL_S);
    CHECK(!memcmp(draft.stored, "!ok\n", 4) && draft.stored_len == 4);
    key(CTRL_Q);
    CHECK(!running);
    CHECK_EQ(draft.closed, 1);
}

// The text filled in by the caller (a file read straight into the editor's buffer), with CRLF
// line ends: taken out for editing, put back on the way out.
TEST(text_filled_in_place_keeps_its_line_ends) {
    reset();
    const char *t = "a\r\nb\r\n";
    fshost_t *h = fshost_new();
    view = fsedit_new(&draft_client, &draft);
    CHECK(h && view);
    char *fill = fsedit_open(view, "notes.txt", strlen(t), 0, &why);
    CHECK(fill != NULL);
    memcpy(fill, t, strlen(t));
    fsedit_opened(view);
    CHECK_EQ(editor_len(fsedit_editor(view)), 4);
    fsedit_run(view, h, &sh);
    key('x');
    key(CTRL_S);
    CHECK(!memcmp(draft.stored, "xa\r\nb\r\n", 7) && draft.stored_len == 7);
    key(CTRL_Q);
    CHECK(!running);
}

// A client with no callbacks: a save says it can't, and closing needs nothing of it.
TEST(a_client_without_callbacks_is_read_and_left) {
    reset();
    static const fsedit_client_t none = {0};
    fshost_t *h = fshost_new();
    view = fsedit_new(&none, NULL);
    CHECK(h && view && fsedit_open_text(view, "notes", "text\n", 5, 0, &why));
    fsedit_run(view, h, &sh);
    key('x');
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: this text can't be saved from here"));
    CHECK(fsedit_editor(view)->modified);
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK(!running);
}

// No memory for the view itself: the caller is told, and has nothing to give back.
TEST(no_memory_for_the_view_is_null) {
    reset();
    no_small_block = true;
    CHECK(fsedit_new(&draft_client, &draft) == NULL);
    no_small_block = false;
    CHECK_EQ(released, 0);
    CHECK_EQ(draft.closed, 0);
}

// --- the editor over another view ---------------------------------------------------------------

// A reader: 'o' opens the editor on its draft over itself, 'p' puts another reader on top.
typedef struct {
    screen_t scr;
    prompt_t prompt;
    int results, result;
    bool refused;
} reader_t;

static reader_t readers[FSHOST_DEPTH];
static int nreaders;
static const fsview_ops_t reader_ops;

static void no_begin(void *ctx) { (void)ctx; }
static size_t no_row(void *ctx, int r, char *out) { (void)ctx; (void)r; (void)out; return 0; }
static void no_cursor(void *ctx, int *row, int *col, bool *shown) {
    (void)ctx;
    *row = *col = 1;
    *shown = false;
}

static reader_t *new_reader(void) {
    reader_t *r = &readers[nreaders++];
    memset(r, 0, sizeof(*r));
    screen_init(&r->scr, no_begin, no_row, no_cursor, r);
    prompt_init(&r->prompt);
    return r;
}

static void reader_key(fshost_t *h, void *self, int k) {
    reader_t *r = self;
    if (k == 'p') {
        reader_t *n = new_reader();
        CHECK(fshost_open(h, &reader_ops, n, &n->scr, &n->prompt));
    } else if (k == 'o') {
        view = fsedit_new(&draft_client, &draft);
        CHECK(view && fsedit_open_text(view, "draft", "body\n", 5, 0, &why));
        if (!fsedit_show(view, h)) {
            r->refused = true;
            fsedit_discard(view);
            view = NULL;
        }
    }
}

static void reader_result(fshost_t *h, void *self, int result) {
    (void)h;
    reader_t *r = self;
    r->results++;
    r->result = result;
    strcat(events, "result ");
}

static void reader_resize(void *self, int rows, int cols) { (void)self; (void)rows; (void)cols; }
static void reader_free(void *self) { (void)self; }     // the readers are the test's own

static const fsview_ops_t reader_ops = {
    .key = reader_key,
    .resize = reader_resize,
    .result = reader_result,
    .free = reader_free,
};

static fshost_t *start_reader(void) {
    reset();
    nreaders = 0;
    fshost_t *h = fshost_new();
    reader_t *r = new_reader();
    CHECK(h != NULL);
    fshost_run(h, &sh, &reader_ops, r, &r->scr, &r->prompt);
    return h;
}

TEST(a_view_opens_the_editor_and_learns_how_it_ended) {
    fshost_t *h = start_reader();
    key('o');
    CHECK(view != NULL);
    CHECK_EQ(fshost_depth(h), 2);
    type("Hi ");                            // the keys are the editor's now
    key(CTRL_S);
    CHECK(!memcmp(draft.stored, "Hi body\n", 8) && draft.stored_len == 8);
    key(CTRL_Q);
    CHECK(running);                         // the reader is still there
    CHECK_EQ(fshost_depth(h), 1);
    CHECK_EQ(draft.closed, 1);
    CHECK_EQ(readers[0].results, 1);
    CHECK_EQ(readers[0].result, FSEDIT_SAVED);
    CHECK(!strcmp(events, "closed result "));   // the draft's state is settled before the result

    key('o');                               // and again: dropped this time
    key('x');
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK_EQ(fshost_depth(h), 1);
    CHECK_EQ(readers[0].results, 2);
    CHECK_EQ(readers[0].result, FSEDIT_DISCARDED);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_full_stack_leaves_the_editor_with_its_opener) {
    fshost_t *h = start_reader();
    key('p');
    key('p');
    key('p');
    CHECK_EQ(fshost_depth(h), FSHOST_DEPTH);
    key('o');
    CHECK(readers[3].refused);
    CHECK_EQ(fshost_depth(h), FSHOST_DEPTH);
    CHECK(strstr(readers[3].prompt.msg, "too many") != NULL);   // the host said why
    CHECK_EQ(draft.closed, 0);              // never shown: the opener gave it back itself
    CHECK(!job(&sh, job_arg, true));
}

// The session ends with the editor over a view: both go, the editor's client hears "cancelled".
TEST(a_cancel_under_a_stacked_editor_reaches_its_client) {
    start_reader();
    key('o');
    key('x');
    CHECK(!job(&sh, job_arg, true));
    CHECK_EQ(draft.closed, 1);
    CHECK(draft.cancelled);
    CHECK_EQ(draft.ended, FSEDIT_DISCARDED);
    CHECK_EQ(readers[0].results, 0);        // no result for a view that is going too
}

TEST_MAIN(
    RUN(a_save_hands_the_text_to_the_program);
    RUN(a_long_text_is_exported_in_pieces);
    RUN(a_failed_save_leaves_the_text_unsaved);
    RUN(closing_with_nothing_changed_says_so);
    RUN(saved_then_changed_then_dropped_is_both);
    RUN(a_later_failed_save_does_not_unsay_the_first);
    RUN(the_session_going_away_closes_it_cancelled);
    RUN(the_callers_limit_is_the_most_text);
    RUN(the_editors_own_limit_without_one);
    RUN(the_room_follows_what_the_heap_can_spare);
    RUN(memory_others_can_give_back_is_asked_for_before_refusing);
    RUN(the_room_is_halved_when_no_block_that_size_is_free);
    RUN(nothing_of_the_text_is_left_in_what_is_given_back);
    RUN(a_refused_view_opens_on_other_text);
    RUN(text_filled_in_place_keeps_its_line_ends);
    RUN(a_client_without_callbacks_is_read_and_left);
    RUN(no_memory_for_the_view_is_null);
    RUN(a_view_opens_the_editor_and_learns_how_it_ended);
    RUN(a_full_stack_leaves_the_editor_with_its_opener);
    RUN(a_cancel_under_a_stacked_editor_reaches_its_client);
)
