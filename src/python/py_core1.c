// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A Python script on core 1: py_run.c's interpreter over script/script_core1.h's services
// (docs/design/micropython.md §4, §5).

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/core1.h"
#include "core/core1_statics.h"
#include "core/core1_tick.h"
#include "python/py_lang.h"
#include "python/py_run.h"
#include "script/script_bridge.h"
#include "script/script_core1.h"
#include "script/script_host.h"
#include "script/script_runner.h"

// What a script may use of core 1's stack. The rest is for what runs below a check: the deepest C path
// without one, a request to core 0, an interrupt.
#ifndef PY_STACK
#define PY_STACK (24 * 1024)
#endif

// A script asked to stop gets KeyboardInterrupt, and this long for its `finally`; then it is aborted.
#define PY_ABORT_US 2000000

CORE1_STATIC_PYTHON static uint64_t stop_seen_us;       // when the stop was first seen; 0: not yet
CORE1_STATIC_PYTHON static script_file_mark_t file_mark; // the file being read: its last piece
CORE1_STATIC_PYTHON static char home_lib[SCRIPT_HOME_MAX + 4];  // <the user's home>/lib
CORE1_STATIC_PYTHON static size_t report_len;           // of script_job_error()'s text

static py_stop_t poll(void *ctx) {
    (void)ctx;
    core1_pulse.beats++;
    if (!core1_stop_asked())
        return PY_GO;
    uint64_t now = script_now_us();
    if (!stop_seen_us)
        stop_seen_us = now;
    return now - stop_seen_us >= PY_ABORT_US ? PY_ABORT : PY_INTERRUPT;
}

// The interpreter's report of an error goes into the job's error text, which core 0 prints. What doesn't
// fit pushes out the front: a traceback's last line says what it was.
static void report(const char *s, size_t len) {
    size_t cap;
    char *text = script_job_error(&cap);
    size_t room = cap - 1;
    if (len > room) {
        s += len - room;
        len = room;
    }
    if (report_len + len > room) {
        size_t gone = report_len + len - room;
        memmove(text, text + gone, report_len - gone);
        report_len -= gone;
    }
    memcpy(text + report_len, s, len);
    report_len += len;
    text[report_len] = '\0';
}

static void write_text(void *ctx, const char *s, size_t len, bool err) {
    (void)ctx;
    if (err)
        report(s, len);
    else
        script_print(s, len);
}

static const char *read_file(void *ctx, const char *path, uint32_t offset, const unsigned char **data,
                             size_t *len) {
    (void)ctx;
    if (!offset)
        memset(&file_mark, 0, sizeof(file_mark));
    uint32_t n;
    script_result_t r;
    if (path) {
        const char *whole = script_path(path);
        if (!whole)
            return "path too long";
        r = script_read_marked(whole, offset, &file_mark, data, &n);
    } else {
        r = script_read_to_run(script_job.path, offset, &file_mark, data, &n);
    }
    if (r != SCRIPT_OK)
        return script_error();
    *len = n;
    return NULL;
}

static const char *stat_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    script_stat_t st = {0};
    const char *whole = script_path(path);
    script_result_t r = whole ? script_stat(whole, &st) : SCRIPT_NOT_FOUND;
    // A place the user may not look in has nothing for them; the search goes on. A card error ends it.
    if (r != SCRIPT_OK && r != SCRIPT_NOT_FOUND && r != SCRIPT_REFUSED)
        return script_error();
    *kind = r != SCRIPT_OK ? PY_IS_NOTHING : st.dir ? PY_IS_DIR : PY_IS_FILE;
    return NULL;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    uint32_t n = 0;
    if (script_random(&n, sizeof(n)) != SCRIPT_OK)
        n = (uint32_t)script_now_us();
    return n;
}

static void py_entry(void *arg) {
    (void)arg;
    static const py_ops_t ops = {write_text, poll, read_file, stat_file, seed, NULL};
    uint64_t t0 = script_now_us();
    script_job_begin();
    if (script_job.home[0])
        snprintf(home_lib, sizeof(home_lib), "%s/lib", script_job.home);
    py_script_t script = {
        .name = script_job.code ? "-e" : script_job.path,
        .code = script_job.code,
        .code_len = script_job.code_len,
        .args = script_job.args,
        .args_len = script_job.args_len,
        .lib = {script_job.home[0] ? home_lib : NULL, CARD_PYTHON_LIB},
    };
    size_t used;
    py_result_t r = py_run(&script, script_job.mem->arena, script_job.mem->arena_len, PY_STACK, &ops, &used);
    if (r == PY_NO_HEAP)
        report("not enough memory to start", 26);
    else if (r == PY_STOPPED && !report_len)
        report("interrupted", 11);
    else if (report_len) {                      // core 0 ends the line
        size_t cap;
        char *text = script_job_error(&cap);
        if (text[report_len - 1] == '\n')
            text[report_len - 1] = '\0';
    }
    script_job_end(r == PY_DONE, (uint32_t)used, (uint32_t)((script_now_us() - t0) / 1000));
}

// What the `core1` health check calls the task: `python -e`, or the script's file.
static const char *detail(void) {
    const script_job_t *job = script_host_job();
    if (!job)
        return "python";
    if (job->code)
        return "python -e";
    const char *slash = strrchr(job->path, '/');
    return slash ? slash + 1 : job->path;
}

const core1_kind_t py_kind = {
    .name = "python",
    .entry = py_entry,
    .stack = CORE1_STACK,
    .resettable = false,
    .detail = detail,
    .beat = "steps",
    .boxed = true,
    .user = true,
    .tick = core1_tick_nothing,         // the alarm, for its sleeps: nothing to do in a tick
    .patience_s = 10,                   // as Lua's
    .vars = CORE1_VARS_PYTHON,
    .answered = script_answered,
    .taken = script_taken,
    .cut = script_host_cut,
    .row = script_host_row,
    .kill = script_host_kill,
    .at_prompt = script_host_at_prompt,
};
