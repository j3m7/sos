// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PIPE_H
#define SOS_PIPE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "shell/words.h"

// Pipelines: `<command> | grep x | head 5 | more` and `<command> > file`
// (docs/design/shell-pipes.md, docs/design/shell-quoting.md §3). The command is
// the producer, run by shell_execute() as any other line; every byte it writes passes through
// the filters as it is written (on the producer's call stack, inside shell_core.c's
// write_out()), and the last stage hands it to the sink: the terminal, or the capture that
// `more` pages. Nothing is buffered between stages. Pure C over the heap and shell_printf(), so
// it builds on the host for unit tests.

#define PIPE_STAGES_MAX 4       // filters in one line (the sink `more` and a redirect not counted)
#define PIPE_LINE_MAX   512     // grep's partial-line buffer; a longer line is cut into pieces
#define PIPE_PATTERN_MAX 64     // grep's text
#define PIPE_LABEL_MAX  256     // grep's file name before each line (a file form's, #986)
#define TAIL_MAX        4096    // tail's ring: it keeps at most this many bytes
#define PIPE_CMDS_MAX   3       // commands in one line (`fetch <url> - | gunzip | tar x`)
#define PIPE_RING       4096    // a ring between two commands: what the writer is offered
#define PIPE_IN_END     (-1)    // pipe_ring_get(): the input ended cleanly
#define PIPE_IN_FAILED  (-2)    // ... or the command before failed or was stopped

typedef struct shell shell_t;   // shell.h
typedef struct pipe_stage pipe_stage_t;
typedef struct pipeline pipeline_t;

typedef struct {
    const char *name;
    // Parse the stage's words (argv[0] is its name, argv[argc] NULL) into a new stage on
    // HEAP_EDIT; NULL after printing why. The words are the line's: copy what is kept.
    pipe_stage_t *(*open)(shell_t *sh, int argc, char **argv);
    // Bytes from the stage before; pass on what it keeps with pipe_emit(st, buf, len).
    void (*write)(pipe_stage_t *st, const char *buf, size_t len);
    // The producer has finished: flush what is held (tail's lines, wc's counts, grep's partial
    // line).
    void (*end)(pipe_stage_t *st);
    // Free the state. Called after end(), or instead of it when the line is cancelled.
    void (*close)(pipe_stage_t *st);
    // Once a main-loop pass while the line runs, outside any write (pipe_tick()); NULL for none.
    // tee syncs its file here when the stream has stalled.
    void (*tick)(pipe_stage_t *st);
    // A file form's files (fileform.h): called on the line's first stage only, before a file's
    // bytes with its name as typed, and after them with NULL. `many`: the line names more than
    // one file, so the stage marks which file its output comes from (grep's prefix, head's
    // header, wc's line per file). After the last file one more call with NULL, no file open,
    // ends the files (wc's total when none could be read). The name lives until the call with
    // NULL only, and the job can end, freeing it, without that call (cancelled mid-file, then
    // end() flushes): a stage that needs the name later copies it (grep's label). NULL for a
    // filter that takes no files.
    void (*file)(pipe_stage_t *st, const char *name, bool many);
} pipe_filter_t;

// The start of every stage's state (each filter's struct begins with one).
struct pipe_stage {
    const pipe_filter_t *f;
    pipe_stage_t *next;         // NULL: the sink comes next
    pipeline_t *pipe;           // the line it belongs to
};

// PIPE_SINK_CAPTURE: `watch`'s inner line (shell_capture_start(), #718): kept in a fixed block,
// never shown by the shell; the caller, a full-screen job, draws it.
typedef enum { PIPE_SINK_TERMINAL, PIPE_SINK_PAGER, PIPE_SINK_CAPTURE } pipe_sink_t;

// Where the last stage's bytes go (shell_core.c: the terminal, or the pager's capture).
typedef void (*pipe_out_fn)(shell_t *sh, const char *buf, size_t len);

// Where a command's messages go: `2>`, `2>>` and `2>&1`.
typedef enum {
    PIPE_ERR_TERMINAL,          // nothing was said about them
    PIPE_ERR_OUT,               // 2>&1: with its output
    PIPE_ERR_UNDER,             // 2>&1 before a `>`: where the output went without that
    PIPE_ERR_NULL,              // 2>/dev/null
    PIPE_ERR_FILE,              // into err_file
} pipe_err_t;

// One shell's pipeline (shell_t.pipe). Idle when `first` is NULL and `sink` is the terminal.
struct pipeline {
    pipe_stage_t *first;        // the filters, or NULL when the line has none
    bool done;                  // a stage closed the stream (head) or the capture is full: drop
                                // what follows, end the producer
    bool failed;                // a command of the line failed (shell_job_failed()), or a tee or `>` file
                                // couldn't be written
    bool broken;                // ... or was stopped, before its output's end: a tee or `>` file says, at
                                // the end, that it is incomplete (not after shell_job_failed_whole())
    bool stopped;               // a tee or `>` file couldn't be written, and what comes after that is
                                // dropped: broken as soon as something is
    bool file_before;           // a file stage sits earlier in the line (between two commands):
                                // head here doesn't end the line, which drains into the file
    bool discard;               // ... and has shut: what comes is dropped, the line goes on
    bool drain;                 // q left the pager over a file stage: the producer runs on to
                                // its end as the shell's job (shell_core.c), nothing shown
    bool file_form;             // `head <file>`: the first stage and the producer are one command
    bool file_skip;             // the first stage has what it wants of the file being read
                                // (head in a file form): the producer goes on to the next
    pipe_sink_t sink;           // PIPE_SINK_PAGER only while capturing for `more`
    bool to_file;               // the line ends in `> path`: nothing reaches the terminal, so
                                // its room is no measure of how much the line takes
    pipe_out_fn out;            // the sink's function
    pipe_err_t err;             // the messages of the command before `first`
    pipe_stage_t *err_file;     // a quiet tee, outside the chain: only messages reach it
    bool output;                // the command has written some: what isn't a message
    bool err_aside;             // the shell says something of the line's files: to the terminal
    shell_t *sh;
    bool pending;               // the producer is a job: the line ends when it does
    bool aside;                 // output from outside the line (a chat message, between
                                // shell_hide_input() and shell_show_input()): straight to the
                                // terminal
    // `| more` with a producer that is a job: the pager starts on the first output and steps
    // the producer itself (shell_pipe_feed()); the producer's job is kept here meanwhile.
    bool call;                  // the capture is shell_capture_call()'s (a C entry, not a line)
    bool paging;                // the pager is on screen while the producer runs: the shell's
                                // output goes to the terminal (the pager's frames) ...
    bool capturing;             // ... except during the producer's steps, which go to the line
    bool (*prod)(shell_t *sh, void *arg, bool cancel);  // the producer (a shell_job_fn)
    void *prod_arg;
    bool released;              // it asked a question while paged: the pager has left, and the
                                // shell shows the text and the question (and resumes `prod`)
    bool page_later;            // the pager couldn't start early: page when the producer ends
    // `| more`: the output is kept (a HEAP_EDIT block) instead of sent, up to SHELL_PIPE_MAX
    // bytes, then handed to the pager (shell_page()).
    char *buf;                  // NULL when not capturing
    size_t len, cap;
    bool cut;                   // output past SHELL_PIPE_MAX was dropped
    bool oom;                   // ... or because memory ran out
    char name[64];              // the command line, for the pager's status row
};

// The card side of `tee` (files.c on the firmware; the host tests provide their own). pipe.c
// holds no file layer: it calls these three, whose strong definitions replace the weak ones in
// pipe.c that refuse for want of a card. A handle is opaque to pipe.c.
typedef struct pipe_file pipe_file_t;

// Resolve `name` against the shell's working directory into `path` (`size` bytes; PIPE_FILE_PATH
// is enough) and check that the shell may write it (the check and message of `echo`). False
// after printing why ("tee: ..."). Run when the line is parsed, so a refusal comes before the
// command runs; the file itself is opened later (a typo in a later stage must not truncate it). It mounts the card if it isn't, and sets *card to the card mounted then
// (fs_card_id()), for pipe_file_open().
bool pipe_file_check(shell_t *sh, const char *name, char *path, size_t size, uint32_t *card);
#define PIPE_FILE_PATH 256      // a resolved path (files.c's PATH_LEN)

// Open the checked `path`: replaced, or appended to, as the shell `sh` (the line's: files.c
// opens through the file layer with files_cred(sh)). Holds the card's files (files_hold()) until
// pipe_file_close(). NULL with *why set to the error as text: it prints nothing itself, because
// it may run inside the line (on the first output), where a message would re-enter the stages.
// Refused ("the card changed") if the card isn't `card` (pipe_file_check()'s) any more: after a
// card is pulled and one is put back, `path` names a file on the card mounted then (#446).
pipe_file_t *pipe_file_open(shell_t *sh, const char *path, bool append, uint32_t card,
                            const char **why);

// Write `len` bytes (all of them or an error). NULL when written, else the error as text.
const char *pipe_file_write(pipe_file_t *f, const char *buf, size_t len);

// Once a pass while the line runs: sync the file if something written to it is a second old
// and still unsynced (a stream that has stalled; a flowing one syncs on its writes). NULL, or
// the error as text.
const char *pipe_file_tick(pipe_file_t *f);

// Close and release the handle (the card's files too). NULL, or the error as text (the file may
// not have been written out).
const char *pipe_file_close(pipe_file_t *f);

// The stages after `|` for Tab, with each one's options, are pipe_stage_table (declared in
// complete.h, which knows shell_cmd_t).

// Build the chain from the words after the command: w->v[start] is the line's first operator
// (a '|' or a redirect; words.h), and the rest follows the grammar of shell-quoting.md §3:
//   [ '|' stage ]* [ ('>' | '>>') path ]
// with one `2> path`, `2>> path` or `2>&1` after a command's or stage's words, or behind the last path.
// It sets `err` if it is the command's; a filter has no messages but of its usage, so for one it changes
// nothing, and a file is refused. The path /dev/null is no file: what goes there is dropped.
// '|' is always a pipe, and the word after it must be a stage name (grep, head, tail, wc, tee,
// more); `more` only last and never with a redirect; a redirect takes one path and ends the
// line, and becomes a quiet tee (the file only, nothing passed on) after the last filter. The
// whole line is checked before any stage opens. The filters go on HEAP_EDIT, and the sink is
// the pager with `more` last, else the terminal; `to_file` is set when a redirect ends the
// line. False after printing why (a grammar error, a stage's usage, a refused path) or when
// memory ran out: then nothing is allocated. Sets `first`, `sink`, `to_file`, `sh`, and clears
// `done`; the caller sets `out`. The stages copy what they keep of the words.
bool pipe_open(shell_t *sh, pipeline_t *p, words_t *w, int start);

// Open the file of the line's `> path` now, if it has one that isn't open: its command is about to run
// (as in sh, it doesn't if the file can't be opened). False after printing why.
bool pipe_redirect_open(pipeline_t *p);

// A message of the line's command, for PIPE_ERR_NULL and PIPE_ERR_FILE. When the file can't be written, that is
// said on the terminal, and so is this and what comes after it.
void pipe_err_write(pipeline_t *p, const char *buf, size_t len);

// A message of `grep x <file> 2>&1`, whose command and first filter are one: past that filter.
void pipe_form_write(pipeline_t *p, const char *buf, size_t len);

// The command's messages go to the terminal from now on, and their file is closed.
void pipe_err_drop(pipeline_t *p);

// The line's command is refused and doesn't run: the file of its `> path`, if not open yet, stays as it is.
void pipe_redirect_never(pipeline_t *p);

// Bytes from the producer, into the first stage (or the sink when there is none). Dropped once
// `done`.
void pipe_write(pipeline_t *p, const char *buf, size_t len);

// The command is ended before its output's end, or some of that was dropped: broken, if that is because a
// file couldn't be written.
void pipe_lost(pipeline_t *p);

// The producer has finished: end() each filter in order (what they hold goes on to the sink),
// then close() them. `first` is NULL and `done` false afterwards; the sink is the caller's.
void pipe_end(pipeline_t *p);

// The line is cancelled: close() each filter without end(). As pipe_end() afterwards.
void pipe_close(pipeline_t *p);

// Move a line's pipeline from `src` to `dst` (a background job's, parked while another job is
// stepped: docs/design/jobs.md §3.1): copied whole, and its stages pointed at `dst`. `src` is left
// as it was, for the caller to reset or overwrite.
void pipe_move(pipeline_t *dst, const pipeline_t *src);

// Once a main-loop pass while the line runs (shell_poll()): each stage's tick().
void pipe_tick(pipeline_t *p);
// Has it a stage that ticks (tee, `>`)?
bool pipe_ticks(const pipeline_t *p);

// Nothing more past the file stage, but the stream goes on into the file: the last tee stops
// passing bytes on, or (a file earlier in the line) everything here is dropped. False when the
// line has no file stage (then there is nothing to drain into).
bool pipe_drain(pipeline_t *p);

// Does the chain hold a `tee` or a `>` (a file stage)? A stage after one that ends early
// doesn't cut the file: the stream is drained (binary-pipes.md §6).
bool pipe_writes_file(const pipeline_t *p);

// Does it hold a filter, `tee` or `more`? Then the last of them, not the command before it, says whether
// the line went well, as in sh. A `>` is none.
bool pipe_filters(const pipeline_t *p);

// --- commands that read a pipe (binary-pipes.md §2) ----------------------------------------

// The command stages of the line after its first command: w->v[start] is the first operator.
// Fills at[] with the index of each '|' whose next word is a command flagged SHELL_STDIN, and
// returns how many (0 to PIPE_CMDS_MAX - 1). -1 after printing why: a command after a '|' that
// doesn't read a pipe, or too many.
int pipe_find_commands(shell_t *sh, const words_t *w, int start, int *at);

// Is `name`, after a '|', a filter stage (grep, head, tail, wc, tee) or the sink `more`, rather
// than a command?
bool pipe_is_stage(const char *name);

// A ring between two commands: the writer's output, the reader's input. Offers PIPE_RING bytes
// of room; a writer that writes more (a command that isn't a job writes all of it before the
// reader runs) grows it, up to SHELL_PIPE_MAX, past which it is `over`.
typedef struct {
    char *buf;                  // HEAP_EDIT
    size_t cap, off, len;       // the bytes waiting are buf[off .. off + len)
    bool end;                   // the writer has ended: nothing more comes
    bool failed;                // ... before its output's end (the reader gets PIPE_IN_FAILED)
    bool discard;               // the reader has ended: what is written goes nowhere
    bool over;                  // a write didn't fit even at SHELL_PIPE_MAX
} pipe_ring_t;

bool pipe_ring_init(pipe_ring_t *r);                    // false: out of memory
void pipe_ring_free(pipe_ring_t *r);
size_t pipe_ring_room(const pipe_ring_t *r);            // what the writer may write now
bool pipe_ring_put(pipe_ring_t *r, const char *buf, size_t len);   // false: over (dropped)
int pipe_ring_get(pipe_ring_t *r, char *buf, size_t len);   // bytes, 0, or PIPE_IN_*

// For filters: pass bytes on to the next stage, or to the sink when there is none.
void pipe_emit(pipe_stage_t *st, const char *buf, size_t len);

// A file form's producer (files.c's `cat-files`): the file `name` starts, or (NULL) the one
// started has ended. Passed to the first stage's file() unless the stream is closed. `many` as
// in pipe_filter_t. pipe_file() clears file_skip.
void pipe_file(pipeline_t *p, const char *name, bool many);

// For head: nothing more is wanted from upstream. With a `tee` before it in the chain, the tee
// stops passing bytes on but the stream goes on to the end, so the file is whole; else the
// stream is closed (`done`).
void pipe_shut(pipe_stage_t *st);

#endif
