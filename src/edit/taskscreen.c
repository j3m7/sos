// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full screen of what runs on core 1. See taskscreen.h.

#include "edit/taskscreen.h"

#include <string.h>

#include "pico/time.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "edit/screen.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "script/script_screen_view.h"

// The first answer waits this long for the terminal's size, after which it is the screen's
// default (24 x 80); fsterm.c draws its first frame by then too.
#define SCREEN_SIZE_WAIT_US 600000u

typedef struct lscr {
    struct lscr *next;
    screen_t scr;
    lsv_t v;
    const taskscreen_ops_t *ops;
    void *job;                          // its task's (ops->there())
    const char *name;                   // ... and its language, say: the next task's may be another by the end
    bool sized;                         // the terminal has said its size
    bool opened;                        // the open has been answered
    uint64_t open_by;                   // ... at the latest then
    bool key_asked;                     // a key request is waiting, until key_until (0: no limit)
    uint64_t key_until;
    bool closing;                       // the task closed it, or it ended
    int ended_by;                       // the key that ends the task (taskscreen_ended_by())
    bool ctrl_c;                        // one came, and the task hasn't taken it
    uint64_t ctrl_c_at, ctrl_c_served;  // ... when, and ops->served_us() then
    bool full;                          // as many keys waited as should (lsv_full()), and more than half do still
    uint64_t full_at, full_served;      // ... since then, as for Ctrl-C; or since it had taken half a queue
    uint32_t taken;                     // ... and so many since
    bool losing;                        // keys were dropped, and the queue hasn't been empty since
    uint32_t burst;                     // keys that came one right behind the other, and the last one
    uint64_t key_at;
    uint32_t dropped;                   // bytes printed while it was open
} lscr_t;

static lscr_t *views;                   // of the open screens, but for forgotten ones
static const void *cut_job;             // the last view to go was this job's
static int cut_by;                      // ... and this key closed it, or 0

static lscr_t *view_of(const void *job) {
    lscr_t *s = views;
    while (s && s->job != job)
        s = s->next;
    return s;
}

static void unlink_view(const lscr_t *s) {
    for (lscr_t **at = &views; *at; at = &(*at)->next)
        if (*at == s) {
            *at = s->next;
            return;
        }
}

bool taskscreen_is_open(const void *job) {
    return view_of(job);
}

bool taskscreen_has_keys(const void *job) {
    const lscr_t *s = view_of(job);
    return s && lsv_has_keys(&s->v);
}

void taskscreen_forget(const void *job) {
    unlink_view(view_of(job));
}

// The host calls `then` in the step that freed the view, so no other view goes in between.
int taskscreen_ended_by(const void *job) {
    return cut_job == job ? cut_by : 0;
}

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

// The size as the task gets it, at the start of an answer's data.
#define SIZE_BYTES 4u
static void screen_size_out(const lscr_t *s, uint8_t *data) {
    put16(data, (unsigned)s->scr.rows);
    put16(data + 2, (unsigned)s->scr.cols);
}

static void lscr_begin(void *ctx) {
    (void)ctx;
}

static size_t lscr_render(void *ctx, int r, char *out) {
    lscr_t *s = ctx;
    return lsv_render(&s->v, r, s->scr.cols, out);
}

static void lscr_cursor(void *ctx, int *row, int *col, bool *shown) {
    lscr_t *s = ctx;
    *row = s->v.crow + 1;
    *col = s->v.ccol + 1;
    *shown = s->v.cshown && s->v.crow < s->scr.rows && s->v.ccol < s->scr.cols;
    if (!*shown)
        *row = *col = 1;
}

static void end_by(fshost_t *h, lscr_t *s, int key) {
    if (s->ops->there(s->job))
        s->ended_by = key;
    fshost_close(h, 0);
}

// The time that the task has for it begins.
static void ctrl_c_waits(lscr_t *s) {
    s->ctrl_c = true;
    s->ctrl_c_at = time_us_64();
    s->ctrl_c_served = s->ops->served_us(s->job);
}

// The time since `at` in which core 0 didn't work for the task; `served`: ops->served_us() then.
static uint64_t own_time(const lscr_t *s, uint64_t at, uint64_t served) {
    uint64_t gone = time_us_64() - at;
    served = s->ops->served_us ? s->ops->served_us(s->job) - served : 0;
    return gone > served ? gone - served : 0;
}

static void hold_from_now(lscr_t *s) {
    s->full_at = time_us_64();
    s->full_served = s->ops->served_us ? s->ops->served_us(s->job) : 0;
    s->taken = 0;
}

// The keys behind those that wait stay in the session.
static bool lscr_keys_wait(void *self) {
    const lscr_t *s = self;
    return s->full && lsv_full(&s->v) && !s->closing && own_time(s, s->full_at, s->full_served) < TASKSCREEN_HOLD_US;
}

// Nobody types so many keys with so little between them: a paste. Nor leaves so many to a program that is still there.
#define PASTE_GAP_US 100000u
#define PASTE_KEYS 32u
#define PASTE_LEFT 16u

static bool amid_paste(const lscr_t *s) {
    return s->losing || s->full || lsv_waiting(&s->v) >= PASTE_LEFT ||
           (s->burst >= PASTE_KEYS && time_us_64() - s->key_at < PASTE_GAP_US);
}

static void lscr_key(fshost_t *h, void *self, int key) {
    lscr_t *s = self;
    uint64_t now = time_us_64();
    s->burst = now - s->key_at < PASTE_GAP_US ? s->burst + 1 : 1;
    s->key_at = now;
    bool own_ctrl_c = s->ops->served_us;
    if (key == (own_ctrl_c ? 0x1c : 0x03)) {
        end_by(h, s, key);
        return;
    }
    if (key == 0x03 && !s->ctrl_c && s->ops->there(s->job))
        ctrl_c_waits(s);
    if (key == 0x0c) {                  // Ctrl-L: drawn again, the size asked again
        screen_invalidate(&s->scr);
        fshost_ask_size(h);
        return;
    }
    uint32_t lost = s->v.lost;
    lsv_key(&s->v, key);
    s->losing = s->losing || s->v.lost != lost;
    if (!s->ops->there(s->job))
        return;
    if (!s->full && lsv_full(&s->v)) {
        s->full = true;
        hold_from_now(s);
    }
    if (lscr_keys_wait(s))
        fshost_pass_full(h);
}

static void lscr_resize(void *self, int rows, int cols) {
    lscr_t *s = self;
    int was_rows = s->scr.rows, was_cols = s->scr.cols;
    screen_resize(&s->scr, rows, cols);
    // Once the task has a size (the open's answer, perhaps the default before the terminal
    // said its own), a different one is a key.
    if (s->opened && (s->scr.rows != was_rows || s->scr.cols != was_cols))
        lsv_resized(&s->v);
    s->sized = true;
}

// How long until the Ctrl-C that the task doesn't take ends it, at the earliest. Not while core 0 works for it: a slow
// save is no hang.
static uint64_t ctrl_c_left(const lscr_t *s) {
    uint64_t gone = own_time(s, s->ctrl_c_at, s->ctrl_c_served);
    return gone < TASKSCREEN_CTRL_C_US ? TASKSCREEN_CTRL_C_US - gone : 0;
}

// The task's request to the open screen, if one waits. Returns when the step is next due.
static uint64_t lscr_serve(fshost_t *h, lscr_t *s, uint64_t now) {
    taskscreen_req_t r;
    if (!s->ops->request(s->job, &r)) {
        if (!s->ops->waits || !s->ops->waits(s->job))
            return FSHOST_NOW;
        fshost_wake_on(h, WAKE_CORE1);
        return FSHOST_NONE;
    }
    bool end;
    switch (r.op) {
    case SOS_CALL_SCREEN_DRAW: {
        int err = lsv_draw(&s->v, r.data, r.len < SOS_SCREEN_DATA ? r.len : SOS_SCREEN_DATA, s->scr.rows,
                           s->scr.cols, &end);
        if (!err && end)
            screen_changed(&s->scr);
        s->ops->answer(s->job, -err, 0);
        break;
    }
    case SOS_CALL_SCREEN_KEY: {
        if (r.room < SIZE_BYTES + sizeof(uint32_t)) {
            s->ops->answer(s->job, -SOS_EINVAL, 0);
            break;
        }
        if (!s->key_asked) {
            s->key_asked = true;
            s->key_until = r.ms == SOS_SCREEN_FOREVER ? 0 : now + (uint64_t)r.ms * 1000u;
        }
        bool due = s->key_until && now >= s->key_until;
        if (!lsv_has_keys(&s->v) && !due && r.ms != 0)
            return s->key_until ? s->key_until : FSHOST_NONE;
        s->key_asked = false;
        uint32_t keys[SOS_SCREEN_KEYS_MAX];
        uint32_t fit = (uint32_t)((r.room - SIZE_BYTES) / sizeof(uint32_t));
        int n = lsv_take(&s->v, keys, fit < SOS_SCREEN_KEYS_MAX ? (int)fit : SOS_SCREEN_KEYS_MAX);
        s->taken += (uint32_t)n;
        s->losing = s->losing && lsv_has_keys(&s->v);
        if (lsv_waiting(&s->v) < LSV_KEYS / 2)
            s->full = false;
        else if (s->taken >= LSV_KEYS / 2)      // it gets on with them
            hold_from_now(s);
        if (s->ctrl_c && !lsv_has_key(&s->v, 0x03))
            s->ctrl_c = false;
        else if (s->ctrl_c && n)                // it is behind those: the task is at its keys
            ctrl_c_waits(s);
        screen_size_out(s, r.data);
        memcpy(r.data + SIZE_BYTES, keys, (size_t)n * sizeof(uint32_t));
        s->ops->answer(s->job, n, (uint32_t)(SIZE_BYTES + (uint32_t)n * sizeof(uint32_t)));
        break;
    }
    case SOS_CALL_SCREEN_CLOSE:
        s->closing = true;
        fshost_close(h, 0);
        s->ops->answer(s->job, 0, 0);
        break;
    case SOS_CALL_SCREEN_OPEN:
        if (s->closing)
            return FSHOST_NOW;          // another, once this one has gone: its job's
        s->ops->answer(s->job, -SOS_EBUSY, 0);
        break;
    default:
        s->ops->answer(s->job, -SOS_ENOSYS, 0);
        break;
    }
    return FSHOST_NOW;
}

static uint64_t screen_work(fshost_t *h, lscr_t *s) {
    if (!s->ops->there(s->job)) {       // freed by `kill`: ops->then() says so
        s->closing = true;
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    s->ops->serve(s->job);
    s->dropped += s->ops->drop_output(s->job);
    if (s->ops->over(s->job)) {
        s->closing = true;              // ... or was stopped: its job says how
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    if (s->closing)
        return FSHOST_NOW;
    uint64_t now = time_us_64();
    if (!s->opened) {
        if (!s->sized && now < s->open_by)
            return s->open_by;
        s->opened = true;
        taskscreen_req_t r;
        if (s->ops->request(s->job, &r) && r.op == SOS_CALL_SCREEN_OPEN) {
            screen_size_out(s, r.data);
            s->ops->answer(s->job, 0, SIZE_BYTES);
        }
        return FSHOST_NOW;
    }
    uint64_t due = lscr_serve(h, s, now);
    if (!s->ctrl_c || s->closing)
        return due;
    uint64_t left = ctrl_c_left(s);
    if (!left) {
        end_by(h, s, 0x03);
        return FSHOST_NOW;
    }
    return due == FSHOST_NONE || due > now + left ? now + left : due;
}

static uint64_t lscr_step(fshost_t *h, void *self) {
    lscr_t *s = self;
    uint64_t due = screen_work(h, s);
    if (!s->ops->beside || s->closing || s->ended_by || !s->ops->there(s->job))
        return due;
    uint32_t wake_on = 0;
    uint64_t other = s->ops->beside(s->job, &wake_on);
    fshost_wake_on(h, wake_on);
    return other < due ? other : due;
}

static void lscr_stop(fshost_t *h, void *self, bool cancel) {
    lscr_t *s = self;
    if (s->ops->ends)
        s->ops->ends(s->job);
    if (cancel)
        return;
    // The rest of a paste isn't typed at the prompt. Who ended it knows that the keys before that are gone.
    bool amid = amid_paste(s);
    if (amid || s->v.lost)
        fshost_drop_input(h, s->v.lost + (amid && !s->ended_by ? lsv_waiting(&s->v) : 0), amid);
    if (s->dropped && !s->ended_by && !(s->ops->shows_dropped && s->ops->shows_dropped(s->job)))
        fshost_say(h, false, "%s: %lu bytes printed while the screen was open were dropped",
                   s->name, (unsigned long)s->dropped);
}

static void lscr_free(void *self) {
    lscr_t *s = self;
    unlink_view(s);
    cut_by = s->ended_by;
    cut_job = s->job;
    lsv_free(&s->v);
    heap_release(HEAP_EDIT, s);
}

#define LSCR_OPS(ends) { .ctrl_c_first = (ends), .end_key = (ends) ? 0 : 0x1c, .keys_wait = lscr_keys_wait, .key = lscr_key, .step = lscr_step, .resize = lscr_resize, \
                         .stop = lscr_stop, .free = lscr_free }
static const fsview_ops_t ctrl_c_ends = LSCR_OPS(true), ctrl_c_is_a_key = LSCR_OPS(false);

bool taskscreen_start(shell_t *sh, const taskscreen_ops_t *ops, void *job, const char *name) {
    fshost_t *h = fshost_new();
    lscr_t *s = h ? heap_zalloc(HEAP_EDIT, sizeof(*s)) : NULL;
    if (!s) {
        fshost_discard(h);
        return false;
    }
    screen_init(&s->scr, lscr_begin, lscr_render, lscr_cursor, s);
    s->ops = ops;
    s->job = job;
    s->name = name;
    s->open_by = time_us_64() + SCREEN_SIZE_WAIT_US;
    s->next = views;
    views = s;
    fshost_then(h, ops->then, job);
    fshost_run(h, sh, ops->served_us ? &ctrl_c_is_a_key : &ctrl_c_ends, s, &s->scr, NULL);
    return true;
}
