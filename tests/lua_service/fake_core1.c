// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fake_core1.h.

#include "fake_core1.h"

#include <assert.h>
#include <string.h>

#include "core/core1.h"
#include "core/core1_statics.h"
#include "files/openfiles_abi.h"
#include "hardware/sync.h"
#include "lua/lua_core1.h"
#include "pico/stdlib.h"
#include "script/script_bridge.h"
#include "script/script_http_ask.h"

// --- the runner --------------------------------------------------------------------------------

const core1_kind_t lua_kind = {.name = "lua", .boxed = true, .patience_s = 10, .cut = script_host_cut,
                               .at_prompt = script_host_at_prompt};
core1_task_t core1_task;
CORE1_STATIC core1_pulse_t core1_pulse;
// Core 1's half of the mailbox (script_core1.c's on the board).
#if SCRIPT_IN_PIECE
CORE1_STATIC_SCRIPT script_told_t *script_me;
static script_told_t **const me_at = &script_me;
void script_core1_told(script_told_t *told) { script_me = told; }
#else                                   // the Pico 2 W's form
CORE1_STATIC_SCRIPT script_own_t script_own_static;
static char *const me_at[1];            // nothing there
void script_core1_told(script_told_t *told) { (void)told; }
#endif

// Lua's own part, which only Lua uses: here for the scribbles and the check at a start.
CORE1_STATIC_LUA uint32_t fake_core1_lua_part[16];

static core1_mem_t memory;
// Core 1's side goes by the memory it was given: script_me is one of a script's statics, and what
// fake_core1_scribble() leaves in it must not matter to core 0.
#if SCRIPT_IN_PIECE
#define script_me ((script_told_t *)(void *)memory.told)
#endif
static const core1_kind_t *kind;
static uint8_t stack[256];                  // core 1's: a body may lie there
static fake_core1_source_fn source;
static unsigned every, barriers;
static bool in_turn;

bool core1_stack_take(void) { return true; }
const core1_mem_t *core1_memory_take(const core1_mem_want_t *want) {
    return core1_task.state == CORE1_IDLE && !memory.block && core1_mem_take(want, &memory) ? &memory
                                                                                           : NULL;
}
void core1_memory_give(void) {
    if (core1_task.state == CORE1_IDLE)
        core1_mem_give(&memory);
}
const char *core1_start(const core1_kind_t *k, void *arg) {
    (void)arg;
    if (core1_task.state != CORE1_IDLE)
        return "core 1 is running lua";
    // Whatever the last script wrote, a new one finds none of it (script_host.c's start_job()): only where its
    // own memory is.
#if SCRIPT_IN_PIECE
    assert(*me_at == script_me);
#endif
    assert(script_me->own == &script_mine[0] && !script_req.seq && !script_ans.path[0]);
    for (const char *p = __core1_script_start; p < __core1_script_end; p++)
        assert(!*p || (p >= (const char *)me_at && p < (const char *)(me_at + 1)));
    for (const char *p = __core1_lua_start; p < __core1_lua_end; p++)
        assert(!*p);
    kind = k;
    core1_task.stop = false;
    core1_task.state = CORE1_RUNNING;
    return NULL;
}
void core1_end(void) {
    if (core1_task.state != CORE1_DONE)
        return;
    kind = NULL;
    core1_mem_give(&memory);
    core1_task.state = CORE1_IDLE;
}
const core1_kind_t *core1_kind(void) { return core1_task.state == CORE1_IDLE ? NULL : kind; }
void core1_stop(void) { core1_task.stop = core1_task.state != CORE1_IDLE; }
void core1_stop_clear(void) { core1_task.stop = false; }
bool fake_core1_not_waiting;                // the runner's word on a script without privilege
bool core1_not_in_line_wait(void) { return fake_core1_not_waiting; }

static bool within(const void *p, size_t len, const uint8_t *start, size_t size) {
    uintptr_t a = (uintptr_t)p, s = (uintptr_t)start;
    return start && a >= s && a - s <= size && len <= size - (a - s);
}
bool core1_owns(const void *p, size_t len) {
    return !len || within(p, len, stack, sizeof(stack)) ||
           within(p, len, memory.block, memory.block_len) ||
           within(p, len, memory.arena, memory.arena_len);
}

// --- the task ------------------------------------------------------------------------------------

void fake_core1_reset(fake_core1_source_fn s) {
    source = s;
    every = barriers = 0;
    fake_core1_not_waiting = false;
}

bool fake_core1_quiet(void) {
    return !every && (!fake_core1_alive() || script_req.seq == script_ans.seq);
}

bool fake_core1_alive(void) {
    return core1_task.state == CORE1_RUNNING && memory.block;
}

static uint8_t byte(void) {
    uint8_t b = 0;
    source(&b, 1);
    return b;
}

static uint32_t word(void) {
    uint32_t w = 0;
    source((uint8_t *)&w, sizeof(w));
    return w;
}

// A length or offset: small, at a limit, or anything.
static uint32_t length(void) {
    static const uint32_t edge[] = {0, 1, 2, 3, 4, SCRIPT_REQ_DATA - 1, SCRIPT_REQ_DATA, SCRIPT_REQ_DATA + 1,
                                    SCRIPT_OUT_SIZE, INT32_MAX, 0x80000000u, UINT32_MAX};
    uint8_t b = byte();
    return b < 96 ? edge[b % (sizeof(edge) / sizeof(edge[0]))] : b < 192 ? word() % 5000 : word();
}

// Text of the script's files, or bytes; not always terminated.
static void text(char *out, size_t cap) {
    static const char *const known[] = {"/f.lua", "/d", "/d/a", "/new", "/", "/d/../f.lua", "", "/none/x"};
    uint8_t b = byte();
    if (b < 200) {
        const char *s = known[b % 8];
        memcpy(out, s, strlen(s) + 1);
    } else {
        memset(out, b, cap);
        source((uint8_t *)out, b - 200u < cap ? b - 200u : cap);
    }
}

void fake_core1_request_number(uint32_t seq) {
    if (fake_core1_alive())
        script_req.seq = seq;
}

void fake_core1_request(uint8_t type) {
    if (!fake_core1_alive())
        return;
    script_req.type = (script_req_type_t)type;
    text(script_req.path, sizeof(script_req.path));
    script_req.offset = length();
    script_req.len = length();
    script_req.arg = length();
    script_req.place = byte() < 128 ? 0 : (uint64_t)word() << 32 | word();
    script_req.run = byte() & 1;
    text((char *)script_job.data, SCRIPT_REQ_DATA);
    if (type == LR_FILES) {
        script_req.call.number = byte() % 24;
        for (int i = 0; i < 4; i++)
            script_req.call.arg[i] = length();
    }
    script_req.seq++;
}

void fake_core1_ask(uint8_t type, const char *path, uint32_t offset, uint32_t arg, const void *data,
                    uint32_t len) {
    assert(fake_core1_alive() && strlen(path) < sizeof(script_req.path) && len <= SCRIPT_REQ_DATA);
    script_req.type = (script_req_type_t)type;
    strcpy(script_req.path, path);
    script_req.offset = offset;
    script_req.arg = arg;
    if (len)
        memcpy(script_job.data, data, len);
    script_req.len = len;
    script_req.seq++;
}

void fake_core1_files(void) {
    if (!fake_core1_alive())
        return;
    static const uint8_t numbers[] = {
        SOS_CALL_OPEN, SOS_CALL_OPEN, SOS_CALL_OPEN, SOS_CALL_CLOSE, SOS_CALL_READ, SOS_CALL_READ, SOS_CALL_WRITE,
        SOS_CALL_WRITE, SOS_CALL_LSEEK, SOS_CALL_LSEEK, SOS_CALL_FSTAT, SOS_CALL_STAT, SOS_CALL_ACCESS,
        SOS_CALL_UNLINK, SOS_CALL_RENAME, SOS_CALL_MKDIR, SOS_CALL_RMDIR, SOS_CALL_CHMOD, SOS_CALL_FSYNC,
        SOS_CALL_OPENDIR, SOS_CALL_OPENDIR, SOS_CALL_READDIR, SOS_CALL_CLOSEDIR,
    };
    static const char *const names[] = {"/f.lua", "/d", "/d/a", "/new", "/d/new", "/d/", "/d/../new", "/none/x"};
    static const uint32_t ways[] = {
        SOS_O_RDONLY, SOS_O_RDWR, SOS_O_RDWR | SOS_O_CREAT, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_TRUNC,
        SOS_O_WRONLY | SOS_O_CREAT | SOS_O_APPEND, SOS_O_RDWR | SOS_O_CREAT | SOS_O_EXCL,
    };
    script_call_t c = {.number = numbers[byte() % sizeof(numbers)]};
    uint8_t which = byte();
    const char *name = names[which % 8];
    uint32_t len = (uint32_t)strlen(name);
    memcpy(script_job.data, name, len);
    c.arg[0] = c.number == SOS_CALL_READDIR || c.number == SOS_CALL_CLOSEDIR ? which % 3u : SOS_FD_FIRST + which % 7u;
    switch (c.number) {
    case SOS_CALL_OPEN:
        c.arg[0] = ways[byte() % (sizeof(ways) / sizeof(ways[0]))];
        c.arg[1] = 0644;
        break;
    case SOS_CALL_READ: case SOS_CALL_FSTAT: case SOS_CALL_READDIR:
        c.arg[1] = length();
        break;
    case SOS_CALL_WRITE:
        len = length();
        break;
    case SOS_CALL_LSEEK:                        // often just past the end: the next write fills a gap
        c.arg[1] = byte() % 4;
        c.arg[2] = byte() & 1 ? word() : word() % 40000;
        c.arg[3] = byte() & 1 ? 0 : word();
        break;
    case SOS_CALL_RENAME: {
        const char *to = names[byte() % 8];
        c.arg[0] = byte() % 8 ? len : length();
        memcpy(script_job.data + len, to, strlen(to));
        len += (uint32_t)strlen(to);
        break;
    }
    case SOS_CALL_STAT: case SOS_CALL_ACCESS: case SOS_CALL_MKDIR: case SOS_CALL_CHMOD:
        c.arg[0] = length();
        break;
    default: break;
    }
    script_req.type = LR_FILES;
    script_req.call = c;
    script_req.len = len;
    script_req.seq++;
}

void fake_core1_unask(void) {
    if (fake_core1_alive())
        script_req.seq = script_ans.seq;
}

void fake_core1_http(void) {
    if (!fake_core1_alive())
        return;
    uint8_t b = byte();
    static const char *const headers[] = {"X-A: 1", "X-B: 2", NULL};
    http_opts_t o = {.method = "POST", .url = "https://example.org/", .content_type = "text/plain",
                     .headers = b & 1 ? headers : NULL, .timeout_ms = 1000};
    size_t len = length();
    // The body: in the arena, the block or the stack, from the start or near the end, or anywhere.
    const uint8_t *in = b & 2 ? memory.arena : b & 4 ? memory.block : stack;
    size_t size = b & 2 ? memory.arena_len : b & 4 ? memory.block_len : sizeof(stack);
    o.body = b & 8 ? in + size - (len < size ? len : 0) : b & 16 ? in + length() : in;
    o.body_len = len;
    size_t n = script_http_pack(script_job.data, SCRIPT_REQ_DATA, &o);
    for (unsigned i = b >> 5; i && n; i--)
        script_job.data[word() % n] = byte();
    script_req.type = LR_HTTP_REQUEST;
    script_req.len = b & 0x80 ? length() : (uint32_t)n;
    script_req.seq++;
}

void fake_core1_print(size_t n) {
    if (!fake_core1_alive())
        return;
    uint32_t head = script_out_head;
    for (size_t i = 0; i < n % (SCRIPT_OUT_SIZE + 1); i++)
        script_job.out[(head + i) % SCRIPT_OUT_SIZE] = (char)(i % 32 ? 'a' + i % 26 : '\n');
    script_out_head = head + (uint32_t)(n % (SCRIPT_OUT_SIZE + 1));
}

void fake_core1_out_head(uint32_t head) {
    if (fake_core1_alive())
        script_out_head = head;
}

static void leave(void) {
    script_left.ok = byte();
    script_left.repl_incomplete = byte();
    script_left.repl_names_len = length();
    script_left.mem_peak = FAKE_CORE1_PAST_ERROR;
    script_left.run_ms = word();
    memset((uint8_t *)&script_left + offsetof(script_left_t, error), 'e',     // no end to it, nor in the
           offsetof(script_left_t, mem_peak) - offsetof(script_left_t, error));   // padding behind it
    source((uint8_t *)script_left.error, byte());
}

void fake_core1_waited_for(void) {
    if (fake_core1_alive() && byte() % 4) {
        text((char *)script_job.data, SCRIPT_REQ_DATA);
        fake_core1_line_done();
    }
}

void fake_core1_line_done(void) {
    if (!fake_core1_alive())
        return;
    leave();
    script_left.repl_done = script_job.repl_seq;
}

void fake_core1_scribble(void) {
    if (!fake_core1_alive())
        return;
    uint8_t *at;
    size_t size;
    switch (byte() % 5) {
    case 0:  at = (uint8_t *)&script_req, size = sizeof(script_req); break;
    case 1:  at = script_job.data, size = SCRIPT_REQ_DATA + SCRIPT_OUT_SIZE; break;
    case 2:  at = (uint8_t *)&script_left, size = sizeof(script_left); break;
    case 3:  at = (uint8_t *)__core1_script_start; size = (size_t)(__core1_script_end - __core1_script_start); break;
    default: at = (uint8_t *)__core1_lua_start; size = (size_t)(__core1_lua_end - __core1_lua_start); break;
    }
    size_t from = word() % size, n = byte();
    source(at + from, n < size - from ? n : size - from);
}

void fake_core1_leave_garbage(void) {
    memset(__core1_script_start, 0xa5, (size_t)(__core1_script_end - __core1_script_start));
    memset(__core1_lua_start, 0xa5, (size_t)(__core1_lua_end - __core1_lua_start));
}

void fake_core1_scribble_at_barriers(unsigned n) {
    every = n;
    barriers = 0;
}

void fake_core1_turn(void) {
    if (!every || in_turn || ++barriers % every)
        return;
    in_turn = true;
    fake_core1_scribble();
    in_turn = false;
}

void fake_core1_forget_request(void) {
    every = 0;
    in_turn = false;
    if (!memory.block)
        return;
    script_req.type = (script_req_type_t)0;
    script_req.seq++;                          // core 0 has its own copy of the last one
}

void fake_core1_end(void) {
    if (!fake_core1_alive())
        return;
    leave();
    core1_task.state = CORE1_DONE;
}

void fake_core1_cut(const char *why) {
    if (!fake_core1_alive())
        return;
    every = 0;
    kind->cut(why);
    core1_task.state = CORE1_DONE;
}
