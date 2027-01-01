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
#include <stdint.h>

#define PY_RELEASE "MicroPython 1.29.0" // the prompt's greeting (py_run.c compares it with lib/micropython)
#define PY_HEAP_MIN 8192u               // less isn't tried

typedef enum {
    PY_GO,                              // run on
    PY_INTERRUPT,                       // raise KeyboardInterrupt, once
    PY_ABORT,                           // end the script now; it can't catch this
} py_stop_t;

typedef enum { PY_OUT, PY_ERR, PY_REPORT } py_text_t;

typedef enum { PY_IS_NOTHING, PY_IS_FILE, PY_IS_DIR } py_kind_t;

typedef struct {
    // Text from the script, its messages (sys.stderr), or the interpreter's report of an error nothing caught.
    void (*write)(void *ctx, const char *s, size_t len, py_text_t what);
    // Asked at every branch the script takes, so it must be quick.
    py_stop_t (*poll)(void *ctx);
    // The piece at `offset` of a module's file, or of the script's own (path NULL): good until the next call;
    // *len 0: the end. NULL, or why it can't be read. A file is read from 0 to its end in one go.
    const char *(*read)(void *ctx, const char *path, uint32_t offset, const unsigned char **data, size_t *len);
    // What is at `path`, for `import`. NULL, or why that can't be said.
    const char *(*stat)(void *ctx, const char *path, py_kind_t *kind);
    uint32_t (*seed)(void *ctx);        // for `random`
    void *ctx;
} py_ops_t;

typedef enum {
    PY_DONE,                            // ran to its end, or sys.exit() with 0 or nothing
    PY_FAILED,                          // an error (reported through write), or sys.exit(other)
    PY_STOPPED,                         // KeyboardInterrupt not caught, or aborted
    PY_NO_HEAP,                         // the heap is too small to start
} py_result_t;

// A prompt: lines typed by a person, one at a time, over one set of variables.
typedef enum { PY_LINE, PY_TAB, PY_QUIT } py_next_t;

typedef struct {
    // Waits for what comes next: *text is a line to run, or the name Tab is to finish, good until `done` or
    // `names`. *reset: what is unfinished is dropped first (Ctrl-C).
    py_next_t (*next)(void *ctx, const char **text, bool *reset);
    void (*done)(void *ctx, bool more); // the line is over; more: its statement goes on in the next one
    char *(*room)(void *ctx, size_t *cap);      // where the names go (py_complete.h)
    void (*names)(void *ctx, size_t len);       // they are there
} py_prompt_t;

#define PY_BLOCK_MAX 16384u             // the most a statement over several lines may have

typedef struct {
    const char *name;                   // in error messages, and sys.argv[0]
    const char *code;                   // its text, code_len bytes; NULL: from ops->read
    size_t code_len;
    const char *args;                   // sys.argv[1..]: words ended by a 0 each, args_len bytes in all
    size_t args_len;
    const char *lib[2];                 // where `import` looks after the script's directory; NULL: none
    const py_prompt_t *prompt;          // a prompt in place of a script (`code` is "" then); its ctx is the ops'
} py_script_t;

// Runs a script, or a prompt until it is left, with the garbage-collected heap in heap[0..heap_len). stack_limit is what the script may
// use of the C stack from here on. *used, unless NULL: the heap in use at the end. One at a time. Nothing
// carries over from one run to the next (on the board core 0 clears `random`'s state before a start).
py_result_t py_run(const py_script_t *script, void *heap, size_t heap_len, size_t stack_limit,
                   const py_ops_t *ops, size_t *used);

// What the running script writes to sys.stderr.
void py_write_err(const char *s, size_t len);

#endif
