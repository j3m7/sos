// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's side of a script, for any language (docs/design/micropython.md §3.1): asking core 0 through
// the mailbox (script_bridge.h), output, waiting, and what the script leaves. Only this file's code
// writes script_req, script_left, script_out_head and script_out_err (tools/lint-script-core1.sh).
//
// - Nothing here raises, jumps, allocates or calls the language. The language raises once a function
//   has returned.
// - A payload is given as a pointer into script_job.data and a text as script_error(): both are good
//   until the next request, so a finaliser makes none: it marks what is to be closed, and the next
//   operation sends it.
// - Where a function says nothing about a stop, the caller looks for one (script_stop_asked()).
// - A path is absolute: script_path()'s, or a buffer the caller filled with script_path_to(). What takes
//   two paths needs buffers. script_path()'s may be used again (a file's next piece, a list's next page)
//   until a request with another path or name overwrites it.

#ifndef SOS_SCRIPT_CORE1_H
#define SOS_SCRIPT_CORE1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/http.h"
#include "script/script_bridge.h"
#include "script/script_health.h"
#include "core/core1.h"

// The script is asked to stop: every loop of its own code looks.
static inline bool script_stop_asked(void) {
#if SCRIPT_IN_PIECE
    return script_me->stop;
#else
    return core1_stop_asked();
#endif
}

// It makes progress: the stop rule's (core/core1_stoprule.h), and `health`'s.
static inline void script_beat(void) {
#if SCRIPT_IN_PIECE
    script_mine->beats++;
#else
    core1_pulse.beats++;
#endif
}

// What it waits for, CORE1_WAIT_*. In a place the runner knows, since the wait is its own.
static inline void script_waits(uint8_t what) {
#if SCRIPT_IN_PIECE
    (void)what;
#else
    core1_pulse.waits += what == CORE1_WAIT_CORE0;
    core1_pulse.waiting = what;
#endif
}

typedef enum {
    SCRIPT_OK,
    SCRIPT_FAILED,                  // script_error() says why
    SCRIPT_NOT_FOUND,               // ... no such file
    SCRIPT_REFUSED,                 // script_stat(): ... the user may not look there
    // Those below have no text of core 0's: the language has its own.
    SCRIPT_SAME,                    // a copy onto itself
    SCRIPT_TOO_LONG,                // a path, a name, a key, or a web request
    SCRIPT_TOO_LARGE,               // a file or a body over its limit
    SCRIPT_STOPPED,                 // not a failure: the script is asked to stop
} script_result_t;

// Why something of several requests didn't work: the text is kept while a clean-up makes more.
typedef struct {
    // A copy: the target failed, not the source; or neither (the two couldn't be compared).
    bool writing, compared;
    char text[sizeof(((script_ans_t *)0)->error)];
} script_fail_t;

// The last request's failure, in words.
const char *script_error(void);

// --- output, waiting ----------------------------------------------------------------------------------

// Into the output ring; waits while it is full, and drops the rest once a stop is asked.
void script_print(const char *s, size_t len);
// The same as a message, stderr's: never into a pipe or a `>` file. In order with what was printed before.
void script_print_err(const char *s, size_t len);
// Sleep until the clock says `until`: SCRIPT_STOPPED once a stop is asked before that. (Not looked at when
// the time has come: a caller that cares asks again.)
script_result_t script_wait_until(uint64_t until);
// The clock, in microseconds since the start: what a script's code reads in place of time_us_64(),
// which needs the timer and so privilege (core/core1_wait.h).
uint64_t script_now_us(void);

// --- paths ----------------------------------------------------------------------------------------------

// `p` resolved against the script's working directory ("." and ".." are core 0's), where the next request
// has its path: good until a request with another path or name. NULL: too long.
const char *script_path(const char *p);
// The same into the caller's buffer; false: too long.
bool script_path_to(char out[SCRIPT_REQ_PATH_MAX], const char *p);
bool script_path_fits(const char *p);

// --- files ----------------------------------------------------------------------------------------------

// The piece of a file at `offset`; *len 0: the end. A whole read compares nothing between its pieces.
script_result_t script_read(const char *path, uint32_t offset, const uint8_t **data, uint32_t *len);
// The next piece of a script's own file, opened to run: core 0 tests its starter's rights at every open,
// and each piece carries the mark of the one before (*mark: kept by the caller between them), so a file
// replaced, given away or unmarked between two pieces stops the load (permissions.md §4).
script_result_t script_read_to_run(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len);
// The next piece of a module's file (SCRIPT_READ_MODULE), *mark as above: one that is replaced, or for root's
// script becomes someone else's to change, between two pieces is refused.
script_result_t script_read_module(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len);

// *size bytes copied, both paths in buffers. SCRIPT_STOPPED: what was copied stays. A failure after part
// was written removes it.
script_result_t script_copy(const char *from, const char *to, uint64_t *size, script_fail_t *why);
script_result_t script_stat(const char *path, script_stat_t *st);
// The names in a directory after *place (0: from its start) in the directory *id (0: any), a page of them
// (script_bridge.h has their form); both then say where the next page starts. *count 0: the end.
script_result_t script_list(const char *path, uint64_t *place, uint32_t *id, const uint8_t **data,
                            uint32_t *len, int64_t *count);
// A list left before its end: core 0 lets go of its directory.
void script_list_close(const char *path);

// A call on the files the script keeps open (files/openfiles_abi.h: SOS_CALL_*): `data` is its path, made
// absolute by script_path_to(), or its bytes, SCRIPT_REQ_DATA at most. *value: its answer, with any data at
// *got; SCRIPT_FAILED: which error (SOS_E*). A write or a read that was cut gives what was moved. What is
// open at the script's end is closed by core 0, a failure of which is the script's.
script_result_t script_call(const script_call_t *call, const void *data, size_t len, int32_t *value,
                            const uint8_t **got, uint32_t *got_len);
// After a read that went well, before the next request: it got all there is. (A short one alone may have
// met an error, which the next says.)
bool script_call_at_end(void);

// --- web requests ---------------------------------------------------------------------------------------
//
// One at a time: start, take the answer, then its body in pieces or into a file, up to its end. A request
// left before that is closed with script_http_close(), which does nothing when none is open.

typedef struct {
    int status;
    const char *reason, *headers;   // headers: "name:value\n" each, headers_len bytes
    uint32_t headers_len, left_out; // header lines left out
} script_http_answer_t;

// SCRIPT_TOO_LONG: the URL and the headers. SCRIPT_STOPPED: it doesn't count as open; if core 0 has it all
// the same, the next one or the job's end drops it.
script_result_t script_http_start(const http_opts_t *o, script_http_answer_t *a);
// The next piece; *len 0: the end, with a script_http_stats_t at *data and the last URL behind it. After
// SCRIPT_STOPPED the request is still open. Every piece but the last is a whole SCRIPT_REQ_DATA, which
// core 0 waits for; `room` is how much more of the body the caller takes, so that one which is already
// more comes at once.
script_result_t script_http_next(const uint8_t **data, uint32_t *len, uint64_t room);
void script_http_close(void);
// Whether an answer with this status is the file asked for (#514); else its body is the reason why not.
bool script_http_is_file(int status);
// The body into `part`, a new file, up to `limit` bytes. SCRIPT_OK: *total bytes, and the end's payload as
// script_http_next() gives it. A failure removes what was written; a stop doesn't.
script_result_t script_http_to_file(const char *part, uint64_t limit, uint64_t *total, const uint8_t **end,
                                    script_fail_t *why);
// After it, with the payload taken: a body of nothing makes an empty file.
script_result_t script_http_file_done(const char *part, uint64_t total);
// `part` over `file`. If that fails, `part` is removed and `file` is as it was.
script_result_t script_http_put_in_place(const char *part, const char *file, script_fail_t *why);

// --- the rest of what core 0 answers -------------------------------------------------------------------

// Texts are cut to what a request holds.
void script_log(unsigned level, const char *s, size_t len);
script_result_t script_wall(const char *s, size_t len, int64_t *shells);
// Returns only when refused.
void script_reboot(const char *why, size_t len);
script_result_t script_time(int64_t *t);        // SCRIPT_FAILED: the clock isn't set
script_result_t script_time_sync(void);
script_result_t script_random(void *out, size_t len);

// A hash (script_hash.h): begin, pieces of at most SCRIPT_REQ_DATA bytes or of a file, then the digest.
script_result_t script_hash_begin(unsigned alg, const void *key, size_t len);     // SCRIPT_TOO_LONG: the key
script_result_t script_hash_piece(unsigned alg, const void *data, size_t len);
script_result_t script_hash_file_piece(unsigned alg, const char *path, bool *more);
script_result_t script_hash_end(const uint8_t **digest, uint32_t *len);

// These answer with a table (script_info.h's records).
script_result_t script_table(script_health_table_t which, uint32_t arg, const uint8_t **data, uint32_t *len);
script_result_t script_scan(const uint8_t **data, uint32_t *len);
script_result_t script_resolve(const char *host, const uint8_t **data, uint32_t *len);
script_result_t script_ping(const char *host, uint32_t count, const uint8_t **data, uint32_t *len);

// What waits for the person or the command before answers a stop as a failure, "interrupted".
script_result_t script_stdin(uint32_t most, const uint8_t **data, uint32_t *len);     // *len 0: the end
// *line NULL: the end of input. The prompt is shorter than SCRIPT_REQ_DATA.
script_result_t script_ask(const char *prompt, const char **line, size_t *len);
// The same, the prompt being what the script printed last, if that has not ended its line.
script_result_t script_ask_here(const char **line, size_t *len);
script_result_t script_screen_open(int *rows, int *cols);
script_result_t script_screen_draw(const void *data, size_t len);      // at most SOS_SCREEN_DATA
script_result_t script_screen_key(uint32_t ms, uint32_t *keys, int *n, int *rows, int *cols);
void script_screen_close(void);

// --- the job ---------------------------------------------------------------------------------------------

// Where a language keeps what it uses of its memory up to date, for `ps` and `time`: two words, bytes it holds now and the most it held.
volatile uint32_t *script_mem_used(void);

// At its start, and at its end with its result. In between the error's buffer is the language's to fill.
void script_job_begin(void);
char *script_job_error(size_t *cap);
void script_job_end(bool ok, uint32_t mem_peak, uint32_t run_ms);
void script_job_floats(size_t peak);            // the most its float conversions held (lua/lua_fp.h)

// The prompt: wait for what core 0 has next. A line is in script_job.repl_line; for a Tab, whose name is
// there, the names go to script_prompt_names().
typedef enum { SCRIPT_PROMPT_LINE, SCRIPT_PROMPT_TAB, SCRIPT_PROMPT_QUIT } script_prompt_t;
script_prompt_t script_prompt_next(void);
char *script_prompt_names(size_t *cap);
void script_prompt_done(bool incomplete);       // the statement goes on in the next line
void script_prompt_tab_done(size_t names_len);

#endif
