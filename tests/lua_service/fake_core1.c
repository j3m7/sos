// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fake_core1.h.

#include "fake_core1.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/core1_statics.h"
#include "core/core1_user.h"
#include "core/runid.h"
#include "files/openfiles_abi.h"
#include "hardware/sync.h"
#include "lua/lua_core1.h"
#include "pico/stdlib.h"
#include "script/script_bridge.h"
#include "script/script_http_ask.h"
#include "script/script_run.h"

uint32_t runid_next(void) { static uint32_t n; return ++n; }

// --- the runner --------------------------------------------------------------------------------

const core1_kind_t lua_kind = {.name = "lua", .boxed = true, .patience_s = 10, SCRIPT_KIND_CORE0};
core1_task_t core1_task;
CORE1_STATIC core1_pulse_t core1_pulse;
// Core 1's half of the mailbox (script_core1.c's on the board).
#if SCRIPT_IN_PIECE
CORE1_STATIC_SCRIPT script_told_t *script_me;
static script_told_t **const me_at = &script_me;
const void *script_core1_me(void) { return &script_me; }
#else                                   // the Pico 2 W's form
CORE1_STATIC_SCRIPT script_own_t script_own_static;
static char *const me_at[1];            // nothing there
#endif

// Lua's own part, which only Lua uses: here for the scribbles and the check at a start.
CORE1_STATIC_LUA uint32_t fake_core1_lua_part[16];

// Each script's, and which of them the calls of fake_core1.h are about: the last one started, or as fake_core1_who() said.
static core1_mem_t memories[SCRIPT_RUNS];
static unsigned cur;
#define memory memories[cur]
// Core 1's side goes by the memory it was given: script_me is one of a script's statics, and what
// fake_core1_scribble() leaves in it must not matter to core 0.
#if SCRIPT_IN_PIECE
#define script_me ((script_told_t *)(void *)memory.told)
#endif
static fake_core1_source_fn source;
static unsigned every, barriers;
static bool in_turn;
bool fake_core1_stack;                      // core 1's own is taken (in the Plus 2 W's form)
bool fake_core1_not_waiting;                // the runner's word on a script without privilege
unsigned fake_core1_news;
unsigned fake_core1_starts;

// Whatever the last script wrote, a new one finds none of it (script_host.c's start_job()): only where its
// own memory is.
static void check_start(void) {
    fake_core1_starts++;
#if SCRIPT_IN_PIECE
    assert(*me_at == script_me);
    // The script reads its own memory and no more of core 0's: what it is pointed at must lie there.
    assert(script_job.mem == &script_me->mem && script_job.mem->arena == memory.arena);
    assert(!script_job.args_len || core1_mem_owns(&memory, script_job.args, script_job.args_len));
    assert(!script_job.code_len || core1_mem_owns(&memory, script_job.code, script_job.code_len));
#endif
    assert(script_me->own == &script_mine[0] && !script_req.seq && !script_ans.path[0]);
    for (const char *p = __core1_script_start; p < __core1_script_end; p++)
        assert(!*p || (p >= (const char *)me_at && p < (const char *)(me_at + 1)));
    for (const char *p = __core1_lua_start; p < __core1_lua_end; p++)
        assert(!*p);
}

#if SCRIPT_IN_PIECE                         // the Plus 2 W's form: a place, with the real script_run.c over it
#define script_stack memory.stack
#define STACK_LEN memory.stack_len
static core1_place_t places[SCRIPT_RUNS];
static core1_place_job_t place_jobs[SCRIPT_RUNS];
static const char *cut_whys[SCRIPT_RUNS];
static int in_slots[SCRIPT_RUNS];           // done, but core 1's loop still has the place: for so many looks
#define mine places[cur]
#define NO(p) ((unsigned)((p) - places))

static int state(void) { return mine.state; }

bool box_chip_ok(shell_t *sh) { (void)sh; return true; }
bool core1_places_stack_take(void) { return fake_core1_stack = true; }
static unsigned free_place(void) {
    unsigned i = 0;
    while (i < SCRIPT_RUNS && (places[i].state != CORE1_IDLE || memories[i].block))
        i++;
    return i;
}
const char *core1_places_refusal(bool script) { (void)script; return free_place() < SCRIPT_RUNS ? NULL : "core 1 has no place"; }
void core1_memory_give(void) { fake_core1_stack = false; }
core1_place_t *core1_place_take(const core1_mem_want_t *want) {
    unsigned i = free_place();
    if (i == SCRIPT_RUNS || !core1_mem_take(want, &memories[i]))
        return NULL;
    cur = i;
    assert(want->stack && want->priv >= sizeof(core1_user_t));
    memset(memory.block, 0, memory.block_len);
    memset(memory.told, 0, memory.told_len);
    memset(memory.priv, 0, memory.priv_len);
    return &mine;
}
const core1_mem_t *core1_place_memory(const core1_place_t *p) { return &memories[NO(p)]; }
bool core1_user_table(core1_regions_t *t, const core1_mem_t *mem, int vars) {
    (void)t, (void)vars;
    return mem == &memory;
}
// Nothing swaps them here: a new script's values are the variables themselves, and what the others have in them is lost.
size_t core1_user_priv(void) { return sizeof(core1_user_t); }
void core1_user_vars(core1_place_t *p, const core1_mem_t *mem, int vars) {
    (void)p, (void)vars;
    assert(mem == &memory);
    core1_statics_clear_scripts();
}
void *core1_user_var(const core1_place_t *p, const void *var) { (void)p; return (void *)(uintptr_t)var; }
const char *core1_place_start(core1_place_t *p, const core1_place_job_t *j) {
    check_start();
    assert(j->name[0] && j->kind->stays && j->kind->doubles && !script_me->stop && p->stop_word == &script_me->stop);
    assert(p == &mine);
    p->stop = false;
    cut_whys[cur] = NULL;
    place_jobs[cur] = *j;
    p->state = CORE1_RUNNING;
    return NULL;
}
void core1_place_give(core1_place_t *p) {
    assert(p->state != CORE1_RUNNING && !in_slots[NO(p)]);
    p->state = CORE1_IDLE;
    core1_mem_give(&memories[NO(p)]);
}
bool core1_place_running(const core1_place_t *p) {
    p->state == CORE1_RUNNING ? (void)(places[NO(p)].waiting = fake_core1_not_waiting ? CORE1_WAIT_NONE : CORE1_WAIT_LINE) : (void)0;
    if (p->state == CORE1_DONE && in_slots[NO(p)]) {
        in_slots[NO(p)]--;
        return true;
    }
    return p->state == CORE1_RUNNING;
}
static void set_stop(core1_place_t *p, bool stop) { *p->stop_word = p->stop = stop; }
void core1_place_stop(core1_place_t *p) { set_stop(p, true); }
void core1_place_stop_clear(core1_place_t *p) { set_stop(p, false); }
void core1_place_news(core1_place_t *p) { (void)p; fake_core1_news++; }
size_t core1_user_stack_peak(const core1_mem_t *mem) { return mem->stack_len; }
const char *core1_user_end_text(core1_user_end_t e) { (void)e; return ""; }
void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) {
    (void)p, (void)f;
    snprintf(why, cap, "fault");
}
void core1_place_bad_text(const core1_place_t *p, const char *what, char *why, size_t cap) {
    (void)p;
    snprintf(why, cap, "%s", what);
}
void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap) {
    snprintf(why, cap, "%s", cut_whys[NO(p)]);
}
void core1_user_entry(core1_place_t *p) { (void)p; }
void fake_core1_stop(bool on) { on ? core1_place_stop(&mine) : core1_place_stop_clear(&mine); }
bool fake_core1_stopping(void) { return mine.stop; }
static void task_over(const char *why) {    // by its own code, or taken off core 1
    cut_whys[cur] = why;
    ((core1_user_t *)mine.arg)->end = why ? CORE1_USER_CUT : CORE1_USER_FINE;
    in_slots[cur] = 1;
    mine.waiting = CORE1_WAIT_NONE;     // as the runner says before the end (core1_turns.c)
    mine.state = CORE1_DONE;
}
bool fake_core1_row(struct core1_row *r) {
    if (state() != CORE1_IDLE)
        place_jobs[cur].kind->row(place_jobs[cur].of, r);
    return state() != CORE1_IDLE;
}
void fake_core1_kill(void) {
    if (state() == CORE1_IDLE)
        return;
    place_jobs[cur].kind->kill(place_jobs[cur].of);
    core1_place_stop(&mine);
}
bool fake_core1_at_prompt(void) { return state() != CORE1_IDLE && place_jobs[cur].kind->at_prompt(place_jobs[cur].of); }
#else                                       // the Pico 2 W's: core 1's only task
static uint8_t core1_stack[256];            // a body may lie there
#define script_stack core1_stack
#define STACK_LEN sizeof(core1_stack)
static const core1_kind_t *kind;

static int state(void) { return core1_task.state; }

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
    check_start();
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
bool core1_owns(const void *p, size_t len) {
    uintptr_t a = (uintptr_t)p, st = (uintptr_t)core1_stack;
    return core1_mem_owns(&memory, p, len) || (a >= st && a - st <= STACK_LEN && len <= STACK_LEN - (a - st));
}
void fake_core1_stop(bool on) { on ? core1_stop() : core1_stop_clear(); }
bool fake_core1_row(struct core1_row *r) { return lua_kind.row(0, r); }
void fake_core1_kill(void) { (void)lua_kind.kill(0); }
bool fake_core1_at_prompt(void) { return lua_kind.at_prompt(); }
bool fake_core1_stopping(void) { return core1_task.stop; }
static void task_over(const char *why) {
    if (why)
        kind->cut(why);
    core1_task.state = CORE1_DONE;
}
#endif

// --- the task ------------------------------------------------------------------------------------

void fake_core1_reset(fake_core1_source_fn s) {
    source = s;
    every = barriers = 0;
    fake_core1_not_waiting = false;
}

void fake_core1_who(unsigned i) {
    cur = i % SCRIPT_RUNS;
}
unsigned fake_core1_current(void) { return cur; }

bool fake_core1_quiet(void) {
    bool quiet = !every;
    unsigned was = cur;
    for (cur = 0; cur < SCRIPT_RUNS; cur++)
        quiet &= !fake_core1_alive() || script_req.seq == script_ans.seq;
    cur = was;
    return quiet;
}

script_told_t *fake_core1_told(void) { return script_me; }
const script_job_t *fake_core1_job(void) {
    return memory.block ? &script_job : NULL;
}

void fake_core1_uses(uint32_t now, uint32_t most) {
    script_left.mem_used[0] = now;
    script_left.mem_used[1] = most;
}

bool fake_core1_alive(void) {
    return state() == CORE1_RUNNING && memory.block;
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
    script_req.what_for = byte() & 3;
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
    script_req.what_for = SCRIPT_READ_DATA;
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
    const uint8_t *in = b & 2 ? memory.arena : b & 4 ? memory.block : script_stack;
    size_t size = b & 2 ? memory.arena_len : b & 4 ? memory.block_len : STACK_LEN;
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
    task_over(NULL);
}

void fake_core1_fail(const char *error) {
    if (!fake_core1_alive())
        return;
    leave();
    script_left.ok = false;
    snprintf(script_left.error, sizeof(script_left.error), "%s", error);
    task_over(NULL);
}

void fake_core1_cut(const char *why) {
    if (!fake_core1_alive())
        return;
    every = 0;
    task_over(why);
}
