// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Runs one Python script in MicroPython (docs/design/micropython.md §4, §5). It knows nothing of
// core 1, the mailbox or the shell: what serves a script comes in as functions, so the host's tests
// run the same code as the board.

#ifndef SOS_PYTHON_PY_RUN_H
#define SOS_PYTHON_PY_RUN_H

#include <stdbool.h>
#include <stddef.h>

#define PY_HEAP_MIN 8192u               // less isn't tried

typedef enum {
    PY_GO,                              // run on
    PY_INTERRUPT,                       // raise KeyboardInterrupt, once
    PY_ABORT,                           // end the script now; it can't catch this
} py_stop_t;

typedef struct {
    // Text from the script, or (err) the interpreter's report of an error nothing caught.
    void (*write)(void *ctx, const char *s, size_t len, bool err);
    // Asked at every branch the script takes, so it must be quick.
    py_stop_t (*poll)(void *ctx);
    void *ctx;
} py_ops_t;

typedef enum {
    PY_DONE,                            // ran to its end, or sys.exit() with 0 or nothing
    PY_FAILED,                          // an error (reported through write), or sys.exit(other)
    PY_STOPPED,                         // KeyboardInterrupt not caught, or aborted
    PY_NO_HEAP,                         // the heap is too small to start
} py_result_t;

// Runs `src` (len bytes, called `name` in error messages) with the garbage-collected heap in
// heap[0..heap_len). stack_limit is what the script may use of the C stack from here on. One at a
// time. Nothing carries over from one run to the next.
py_result_t py_run(const char *src, size_t len, const char *name, void *heap, size_t heap_len,
                   size_t stack_limit, const py_ops_t *ops);

#endif
