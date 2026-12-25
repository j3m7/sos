// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A Python script on core 1: py_run.c's interpreter over script/script_core1.h's services
// (docs/design/micropython.md §4, §5).

#include <string.h>

#include "pico/stdlib.h"

#include "core/core1.h"
#include "core/core1_statics.h"
#include "python/py_lang.h"
#include "python/py_run.h"
#include "script/script_bridge.h"
#include "script/script_core1.h"
#include "script/script_host.h"

// What a script may use of core 1's stack. The rest is for what runs below a check: the deepest C path
// without one, a request to core 0, an interrupt.
#ifndef PY_STACK
#define PY_STACK (24 * 1024)
#endif

// A script asked to stop gets KeyboardInterrupt, and this long for its `finally`; then it is aborted.
#define PY_ABORT_US 2000000

CORE1_STATIC_PYTHON static uint64_t stop_seen_us;       // when the stop was first seen; 0: not yet
CORE1_STATIC_PYTHON static uint32_t file_at;            // the script file: read so far
CORE1_STATIC_PYTHON static script_file_mark_t file_mark;
CORE1_STATIC_PYTHON static size_t report_len;           // of script_job_error()'s text

static py_stop_t poll(void *ctx) {
    (void)ctx;
    core1_pulse.beats++;
    if (!core1_stop_asked())
        return PY_GO;
    uint64_t now = time_us_64();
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

static const char *read_file(void *ctx, const unsigned char **data, size_t *len) {
    (void)ctx;
    uint32_t n;
    if (script_read_to_run(script_job.path, file_at, &file_mark, data, &n) != SCRIPT_OK)
        return script_error();
    file_at += n;
    *len = n;
    return NULL;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    uint32_t n = 0;
    if (script_random(&n, sizeof(n)) != SCRIPT_OK)
        n = (uint32_t)time_us_64();
    return n;
}

static void py_entry(void *arg) {
    (void)arg;
    static const py_ops_t ops = {write_text, poll, read_file, seed, NULL};
    uint64_t t0 = time_us_64();
    script_job_begin();
    py_script_t script = {
        .name = script_job.code ? "-e" : script_job.path,
        .code = script_job.code,
        .code_len = script_job.code_len,
        .args = script_job.args,
        .args_len = script_job.args_len,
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
    script_job_end(r == PY_DONE, (uint32_t)used, (uint32_t)((time_us_64() - t0) / 1000));
}

// What the `core1` health check calls the task: `python -e`, or the script's file.
static const char *detail(void) {
    if (script_job.code)
        return "python -e";
    const char *slash = strrchr(script_job.path, '/');
    return slash ? slash + 1 : script_job.path;
}

const core1_kind_t py_kind = {
    .name = "python",
    .entry = py_entry,
    .stack = CORE1_STACK,
    .resettable = false,
    .detail = detail,
    .beat = "steps",
    .boxed = true,
    .patience_s = 10,                   // as Lua's
    .cut = script_host_cut,
    .show = script_host_show,
    .stop = script_host_stop,
};
