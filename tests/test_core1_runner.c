// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1.c, core 0's side of a task's end: what core 1 is rung for, what it is reset for, and what is
// said. Core 1 is the test, which moves core1_task.state. As built for the Plus 2 W.

#include <setjmp.h>
#include <stdarg.h>
#include <string.h>

#include "core/bgcheck.h"
#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_stoprule.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memguard.h"
#include "core/meter.h"
#include "core/psheap.h"
#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "test.h"

char __core1_reads_start[1], __core1_reads_data[1], __core1_reads_end[1], __core1_priv_start[1];
char __core1_statics_start[1], __core1_statics_end[1];
extern char __end__, __HeapLimit, __flash_binary_end;
char __end__, __HeapLimit, __flash_binary_end;

static uint64_t now = 1000000;
static unsigned resets, rings, clears, gives, inits;
static const box_regs_t *rung_for_;
static bool lock_held, faulted, leaves_told;
static fault_info_t the_fault;
static char logged[512], cut_text[160];
static jmp_buf panicked;
static bool may_panic;

uint64_t time_us_64(void) { return now; }
void panic(const char *fmt, ...) {
    (void)fmt;
    CHECK(may_panic);
    longjmp(panicked, 1);
}
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof logged, fmt, ap);
    va_end(ap);
}

void multicore_reset_core1(void) { resets++; }
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack, size_t len) { (void)entry, (void)stack, (void)len; }
bool multicore_lockout_ready(void) { return true; }
bool flash_safe_execute_core_init(void) { return true; }
bool is_spin_locked(unsigned lock) { return lock_held && lock == 7; }
bool heap_lock_held(void) { return false; }
bool psheap_lock_held(void) { return false; }

void box_cut_init(void) { inits++; }
void box_cut_listen(void) {}
void box_cut(const box_regs_t *regs) { rings++; rung_for_ = regs; }
void box_cut_clear(void) { clears++; rung_for_ = NULL; }
bool box_chip_ok(shell_t *sh) { (void)sh; return true; }

void fault_contain(const void *stack, size_t len, bool program, bool leaves) {
    (void)stack, (void)len, (void)program;
    leaves_told = leaves;
}
bool fault_contained(fault_info_t *f) {
    *f = the_fault;
    return faulted;
}
void fault_contained_clear(void) { faulted = false; }
const char *fault_panic_text(const fault_info_t *f) { (void)f; return NULL; }

static _Alignas(32) uint8_t stack[65536], block[64], arena[256];
void *heap_alloc_reserved(heap_tag_t tag, size_t n) { (void)tag; CHECK(n <= sizeof stack); return stack; }
void heap_release(heap_tag_t tag, void *p) { (void)tag, (void)p; }
bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *m) {
    (void)want;
    *m = (core1_mem_t){ .block = block, .block_len = sizeof block, .arena = arena, .arena_len = sizeof arena };
    return true;
}
void core1_mem_give(core1_mem_t *m) {
    gives += m->block != NULL;
    *m = (core1_mem_t){0};
}

void loop_due(uint64_t at_us) { (void)at_us; }
void loop_wake(uint32_t classes) { (void)classes; }
bool memguard_holds(void) { return true; }
void meter_core1_start(void) {}
void meter_core1_end(void) {}
void core1_mpu_box(const core1_regions_t *t) { (void)t; }
void core1_mpu_own(void) {}
void core1_tick_start(void (*fn)(void)) { (void)fn; }
void core1_tick_stop(void) {}
void core1_tick_off(void) {}
static core1_user_end_t user_end;
static box_regs_t user_regs;
void core1_user_forget(void) { user_end = CORE1_USER_FINE; }
void core1_user_say(core1_user_end_t e) { user_end = e; }
const box_regs_t *core1_user_regs(void) { return &user_regs; }
fault_info_t fault_taken(void) { return the_fault; }
void core1_user_cut(void) {}
bool core1_user_in_line(void) { return false; }
bool core1_user_plan(core1_regions_t *t, const core1_user_mem_t *m) { (void)t, (void)m; return true; }
core1_user_end_t core1_user_ended(void) { return user_end; }
const char *core1_user_end_text(core1_user_end_t e) { (void)e; return "it asked"; }
core1_user_end_t core1_user_run(const core1_kind_t *k, void *arg, core1_span_t low, core1_span_t priv,
                                const core1_mem_t *m) {
    (void)k, (void)arg, (void)low, (void)priv, (void)m;
    return CORE1_USER_FINE;
}
void bgcheck_judge_core1(bgcheck_core1_state_t *s, const bgcheck_core1_in_t *in, health_result_t *out) { (void)s, (void)in, (void)out; }

// --- the kinds ----------------------------------------------------------------------------------------

static box_regs_t regs;
static void entry(void *arg) { (void)arg; }
static bool plan(core1_regions_t *t, const core1_mem_t *m) { (void)t, (void)m; return true; }
static const box_regs_t *leaves(void) { return &regs; }
static void was_cut(const char *why) { snprintf(cut_text, sizeof cut_text, "%s", why); }
static const char *detail(void) { return "/prog"; }
static const char *script_label(void) { return "x.lua"; }
#define KIND .name = "native", .entry = entry, .boxed = true, .patience_s = 1, .plan = plan, .cut = was_cut, \
             .detail = detail, .stops_by_cut = true
static const core1_kind_t leaving = { KIND, .leaves = leaves };
static const core1_kind_t staying = { KIND };
static const core1_kind_t script = { .name = "lua", .entry = entry, .boxed = true, .user = true, .patience_s = 10,
                                     .cut = was_cut, .detail = script_label };

static void begin(const core1_kind_t *k) {
    core1_mem_want_t want = {0};
    CHECK(core1_stack_take() && core1_memory_take(&want));
    CHECK(!core1_start(k, NULL));
    CHECK_EQ(core1_task.state, CORE1_START);
    CHECK_EQ(leaves_told, k->leaves || k->user);
    CHECK(!rung_for_);
    core1_task.state = CORE1_RUNNING;
    resets = rings = clears = gives = 0;
    logged[0] = cut_text[0] = '\0';
}
static void polls(unsigned ms) {        // core 0's loop, every 10 ms
    for (unsigned i = 0; i < ms; i += 10) {
        now += 10000;
        core1_poll();
    }
}
static void until_rung(void) {
    for (int i = 0; i < 200 && !rings; i++)
        polls(10);
    CHECK_EQ(rings, 1);
}
static void over(void) {
    core1_task.state = CORE1_DONE;
    core1_poll();
    core1_end();
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(gives, 1);
}

TEST(boot_readies_the_ring) {
    core1_boot();
    CHECK_EQ(inits, 1);
}

TEST(an_end_needs_no_reset) {
    begin(&leaving);
    polls(2000);
    over();
    CHECK_EQ(resets + rings, 0);
    begin(&staying);                    // the others keep theirs
    over();
    CHECK_EQ(resets, 1);
}

TEST(a_stop_ignored_rings_once_and_the_program_is_named) {
    begin(&leaving);
    core1_stop();
    polls(900);
    CHECK_EQ(rings, 0);
    polls(150);
    CHECK_EQ(rings, 1);
    CHECK(rung_for_ == &regs);
    polls(30);
    CHECK_EQ(rings, 1);
    char why[160];
    core1_task.state = CORE1_DONE;
    core1_poll();
    core1_cut_text(why, sizeof why);
    CHECK(!strcmp(why, "/prog: stopped"));
    CHECK(strstr(logged, "/prog stopped: it made no call"));
    core1_end();
    CHECK_EQ(resets, 0);
    CHECK(!cut_text[0]);
    begin(&leaving);                    // the next one isn't rung for
    polls(1500);
    CHECK_EQ(rings, 0);
    over();
    CHECK_EQ(resets, 0);
}

TEST(a_ring_not_answered_ends_in_a_reset) {
    begin(&leaving);
    core1_stop();
    until_rung();
    polls(90);
    CHECK_EQ(resets, 0);
    polls(20);
    CHECK_EQ(resets, 1);
    CHECK(!rung_for_);
    CHECK_EQ(core1_task.state, CORE1_DONE);
    CHECK(strstr(cut_text, "had to be reset"));
    CHECK(strstr(logged, "couldn't be taken off it"));
    CHECK_EQ(gives, 0);                 // core 0 may still be in a request that reads its memory
    polls(300);
    CHECK_EQ(resets, 1);
    core1_end();
    CHECK_EQ(gives, 1);
}

// A flash write stops both for seconds: what core 0 didn't see counts little, and a program that is over isn't late.
TEST(a_long_pause_after_a_ring_is_no_reason) {
    begin(&leaving);
    core1_stop();
    until_rung();
    for (int i = 0; i < 3; i++) {
        now += 3000000;
        core1_poll();
    }
    CHECK_EQ(resets, 0);
    now += 3000000;
    over();
    CHECK_EQ(resets, 0);
}

TEST(a_reset_inside_a_lock_stops_the_board) {
    begin(&leaving);
    core1_stop();
    until_rung();
    lock_held = may_panic = true;
    if (!setjmp(panicked)) {
        polls(200);
        CHECK(!"no panic");
    }
    lock_held = may_panic = false;
    CHECK_EQ(resets, 1);
    over();
}

TEST(a_fault_of_a_kind_that_waits) {
    begin(&staying);
    the_fault = (fault_info_t){ .cfsr = 0x82, .addr = 0x20000000, .program = true };
    faulted = true;
    core1_poll();
    CHECK_EQ(resets, 1);
    CHECK(strstr(cut_text, "/prog stopped: "));
    CHECK_EQ(core1_task.state, CORE1_DONE);
    core1_end();
    char why[160];                      // and of one that leaves: the same words
    begin(&leaving);
    core1_task.state = CORE1_DONE;
    core1_fault_text(&the_fault, why, sizeof why);
    CHECK(strstr(why, "/prog stopped: "));
    CHECK(logged[0]);
    core1_end();
    CHECK_EQ(resets, 0);
}

// The runner has said how, core 1 is in its loop, and core 0 says it is over. Before that it "runs": whoever looks
// first must not take it for a script that ended well.
TEST(a_script_ends_without_a_reset_however_it_ends) {
    static const struct { core1_user_end_t e; const char *cut, *log; } S[] = {
        { CORE1_USER_FINE, "", "" },
        { CORE1_USER_FAULTED, "x.lua stopped: bad memory access", "CFSR 0x00000082 address 0x20000000; only the task was ended" },
        { CORE1_USER_BAD_CALL, "x.lua stopped: it asked", "only the task was ended" },
        { CORE1_USER_CUT, "stopped: it ignored the stop, so it was cut off", "ignored a stop for 10 s: it was cut off" },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        begin(&script);
        the_fault = (fault_info_t){ .cfsr = 0x82, .addr = 0x20000000, .program = true };
        if (S[i].e == CORE1_USER_CUT) {
            core1_stop();
            polls(9000);
            CHECK_EQ(rings, 0);
            until_rung();
            CHECK(rung_for_ == &user_regs);
        }
        if (S[i].e) {
            core1_user_say(S[i].e);
            CHECK(core1_running());
            core1_poll();
            CHECK_EQ(core1_task.state, CORE1_DONE);
        }
        CHECK(!strncmp(cut_text, S[i].cut, strlen(S[i].cut)) && !cut_text[0] == !S[i].cut[0]);
        CHECK(strstr(logged, S[i].log));
        over();
        CHECK_EQ(resets, 0);
    }
}

TEST_MAIN(
    RUN(a_script_ends_without_a_reset_however_it_ends);
    RUN(boot_readies_the_ring);
    RUN(an_end_needs_no_reset);
    RUN(a_stop_ignored_rings_once_and_the_program_is_named);
    RUN(a_ring_not_answered_ends_in_a_reset);
    RUN(a_long_pause_after_a_ring_is_no_reason);
    RUN(a_reset_inside_a_lock_stops_the_board);
    RUN(a_fault_of_a_kind_that_waits);
)
