// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full screen of what runs on core 1, on core 0 (docs/design/native.md §13): the task's job becomes the
// one view of a full-screen host (fshost.h). Its step answers the task's requests, its screen draws the rows
// the task sent (script/script_screen_view.h), and its keys wait for the task to ask. The last close, the
// task's or its end, gives the terminal back and the task's own job goes on. What the task prints meanwhile
// would land in the middle of the screen: it is dropped, and counted. No mailbox and no kind of task is
// known here: those are the table's. Core 0 only.

#ifndef SOS_TASKSCREEN_H
#define SOS_TASKSCREEN_H

#include <stdbool.h>
#include <stdint.h>

#include "edit/fshost.h"

// A request for the screen. All but what `data` points at is core 0's own copy.
typedef struct {
    uint32_t op;                        // SOS_CALL_SCREEN_* (edit/taskscreen_abi.h)
    uint32_t ms;                        // ... _KEY: how long at most
    uint32_t room;                      // bytes the task has for the answer's data
    uint32_t len;                       // bytes at `data`
    // SOS_SCREEN_DATA bytes, also for the answer's. The task may change them at any moment: nothing in
    // them is read twice.
    uint8_t *data;
} taskscreen_req_t;

#define TASKSCREEN_CTRL_C_US 5000000u
// With many keys waiting for the task, the rest of a paste waits in the session. A task that hasn't taken half a queue
// in this long doesn't hold it back any more: a Ctrl-C or Ctrl-\ may be in it. What there is no room for then is
// dropped, and that is said at the end.
#define TASKSCREEN_HOLD_US 5000000u

// Each gets the job the screen was opened with.
typedef struct {
    bool (*there)(const void *job);     // the task the screen was opened for hasn't been freed
    void (*serve)(void *job);           // answer its other requests; never end or free it
    uint32_t (*drop_output)(void *job);     // what it printed is dropped: how many bytes
    bool (*over)(void *job);            // it ended or was stopped
    bool (*request)(void *job, taskscreen_req_t *r);    // one for the screen waits; the same until it is answered
    // The result, or below 0 an error's number negated, with `len` bytes of its data.
    void (*answer)(void *job, int32_t value, uint32_t len);
    // Whether the task's side shows the end of what was dropped itself (in `then`): its number of bytes isn't said.
    // NULL: never.
    bool (*shows_dropped)(void *job);
    // Its request is one that waits, and is answered elsewhere: no step is needed until core 1 asks again, or a key.
    // NULL: never.
    bool (*waits)(void *job);
    // Ctrl-C is a key like the others, the task's to answer, and Ctrl-\ (never given to it) ends it. How long core 0 has
    // worked on its requests until now, in microseconds; what it waits for by its own wish (a key, a connection, a
    // time) isn't that. A task that hasn't taken a Ctrl-C after TASKSCREEN_CTRL_C_US without that time is ended by it.
    // NULL: Ctrl-C ends the task, at once.
    uint64_t (*served_us)(void *job);
    // Work that goes on beside the screen, in each step: when it is next due, FSHOST_NOW to FSHOST_NONE, and what may bring that
    // earlier (fshost_wake_on()). NULL: none.
    uint64_t (*beside)(void *job, uint32_t *wake_on);
    // The screen goes, in its shell's step or as the session ends: what runs for the task on this shell ends first. NULL: nothing.
    void (*ends)(void *job);
    fshost_then_fn then;                // the screen has closed (fshost_then()), with the job as its argument
} taskscreen_ops_t;

// From the task's own job, for a request to open that waits: the job is the screen's now, and answers it.
// False: no memory for it, and nothing has changed. `name` goes before what is said, and must stay.
bool taskscreen_start(shell_t *sh, const taskscreen_ops_t *ops, void *job, const char *name);
// Each job may have one, beside those of others in other sessions.
bool taskscreen_is_open(const void *job);
// Keys wait for the task to ask for them. False without a screen.
bool taskscreen_has_keys(const void *job);
// The task is freed under its open screen: the view belongs to its shell, which closes it when it goes on. Another job
// may have the same number by then, with a screen of its own.
void taskscreen_forget(const void *job);
// For `then` alone: the key that closed the job's screen and ends it, Ctrl-C (0x03) or Ctrl-\ (0x1c). 0: none did.
int taskscreen_ended_by(const void *job);

#endif
