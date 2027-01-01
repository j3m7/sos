// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/core1.c and core1_places.c, core 0's side of a task's end and of a program's in its place: what core 1 is
// rung for, what it is reset for, and what is said. Core 1 is the test, which moves the states. As built for the Plus 2 W.

#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "core/bgcheck.h"
#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/core1_stoprule.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/core1_check.h"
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
char __core1_statics_start[1], __core1_statics_end[1], __core1_common_start[1], __core1_common_end[1];
extern char __end__, __HeapLimit, __flash_binary_end;
char __end__, __HeapLimit, __flash_binary_end;

static uint64_t now = 1000000;
static unsigned resets, rings, gives, inits;
static bool lock_held, faulted, leaves_told;
static bool loop_leaves = true;         // core 1's loop returns when it is told that it may
static bool told_to_leave;
static fault_info_t the_fault;
static char logged[512], cut_text[160], cut_text2[160];
static jmp_buf panicked;
static bool may_panic;

uint64_t time_us_64(void) { return now++; }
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

static size_t launched_with;
static unsigned resets_ever, launched_after, resets_at_give;
void multicore_reset_core1(void) { resets++; resets_ever++; }
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack, size_t len) { (void)entry, (void)stack; launched_with = len; launched_after = resets_ever; }
static bool comes_up = true;
bool multicore_lockout_ready(void) { return comes_up; }
bool flash_safe_execute_core_init(void) { return true; }
bool is_spin_locked(unsigned lock) { return lock_held && lock == 7; }
bool heap_lock_held(void) { return false; }
bool psheap_lock_held(void) { return false; }

void box_ring_init(void) { inits++; }
void box_ring_listen(void) {}
static void leaves_at_once(void);
void box_ring(void) { rings++; leaves_at_once(); }
core1_place_t core1_place[CORE1_PLACES];
core1_place_t *volatile core1_slot[CORE1_SLOTS];
volatile uint32_t core1_slots_to;
// What core 1's loop does when a place's own code has returned.
static void core1_done_with(core1_place_t *p) {
    p->state = CORE1_DONE;
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        if (core1_slot[i] == p)
            core1_slot[i] = NULL;
}
static bool obeys;                      // core 1 lets go of what is marked as soon as it is rung for
static void leaves_at_once(void) {
    for (unsigned i = 0; obeys && i < CORE1_SLOTS; i++)
        if (core1_slot[i] && core1_slot[i]->mark)
            core1_done_with(core1_slot[i]);
}
void core1_places_run(void *low) { (void)low; }
uint64_t core1_place_used(const core1_place_t *p) { return 7000 + (uint64_t)(p - core1_place); }
void core1_places_leave(bool leave) {
    told_to_leave = leave;
    if (!leave || !loop_leaves)
        return;
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        CHECK(!core1_place_running(&core1_place[i]));
    if (core1_task.state == CORE1_RUNNING)
        core1_task.state = CORE1_DONE;
}
bool box_chip_ok(shell_t *sh) { (void)sh; return true; }

void fault_contain(const void *stack, size_t len, bool program, bool leaves, bool says) {
    (void)says;
    (void)stack, (void)len, (void)program;
    leaves_told = leaves;
}
bool fault_contained(fault_info_t *f) {
    *f = the_fault;
    return faulted;
}
void fault_contained_clear(void) { faulted = false; }
const char *fault_panic_text(const fault_info_t *f) { (void)f; return NULL; }

static size_t stack_asked;
static unsigned stack_gives;
static _Alignas(32) uint8_t stack[65536], block[64], arena[256];
void *heap_alloc_reserved(heap_tag_t tag, size_t n) { (void)tag; CHECK(n <= sizeof stack); stack_asked = n; return stack; }
void heap_release(heap_tag_t tag, void *p) {
    (void)tag;
    if (p == stack) {
        stack_gives++;
        resets_at_give = resets_ever;
    }
}
static bool no_memory;
bool core1_mem_take(const core1_mem_want_t *want, core1_mem_t *m) {
    if (no_memory)
        return false;
    *m = (core1_mem_t){ .block = block, .block_len = sizeof block, .arena = arena, .arena_len = sizeof arena };
    if (want->priv) {                   // a piece of its own: the sanitizer sees who touches it afterwards
        m->priv_len = (want->priv + 31) & ~(size_t)31;
        m->priv = m->raw[0] = aligned_alloc(32, m->priv_len);
        memset(m->priv, 0xa5, m->priv_len);
    }
    return true;
}
size_t core1_mem_heap(const core1_mem_want_t *w) { return w->priv + w->told + w->stack + w->block; }
void core1_mem_give(core1_mem_t *m) {
    free(m->raw[0]);
    gives += m->block != NULL;
    *m = (core1_mem_t){0};
}

void loop_due(uint64_t at_us) { (void)at_us; }
void loop_wake(uint32_t classes) { (void)classes; }
bool memguard_holds(void) { return true; }
void meter_core1_start(void) {}
meter_id_t meter_core1_line(void) { return 3; }
void meter_core1_end(void) {}
void core1_mpu_box(const core1_regions_t *t) { (void)t; }
void core1_mpu_own(void) {}
void core1_tick_start(void (*fn)(void)) { (void)fn; }
void core1_tick_nothing(void) {}
void core1_tick_stop(void) {}
void core1_tick_off(void) {}
static char checked[HEALTH_TEXT_MAX];   // what the `core1` check says runs
fault_info_t fault_taken(void) { return the_fault; }
void bgcheck_judge_core1(bgcheck_core1_state_t *s, const bgcheck_core1_in_t *in, health_result_t *out) {
    (void)s, (void)out;
    snprintf(checked, sizeof checked, "%s", in->name ? in->name : "");
}

// --- the kinds ----------------------------------------------------------------------------------------

static void entry(void *arg) { (void)arg; }
static bool plan(core1_regions_t *t, const core1_mem_t *m) { (void)t, (void)m; return true; }
static void was_cut(const char *why) { snprintf(cut_text, sizeof cut_text, "%s", why); }
static const char *detail(void) { return "/prog"; }
static const char *script_label(void) { return "x.lua"; }
#define KIND .name = "native", .entry = entry, .boxed = true, .patience_s = 1, .plan = plan, .cut = was_cut, \
             .detail = detail, .stops_by_cut = true
static bool script_row(unsigned i, core1_row_t *r) {
    CHECK(!i && r->id && !strcmp(r->what, "lua"));      // filled in before
    r->uid = 1000;
    return true;
}
static uint32_t killed;
static const char *kill_(uint32_t id) { killed = id; return id == 7 ? "it goes on" : NULL; }
static void was_cut_of(void *of, const char *why) { snprintf(of, sizeof cut_text, "%s", why); }
static void place_entry(core1_place_t *p) { (void)p; }
static void place_row(void *of, core1_row_t *r) {
    CHECK(of && r->id && !r->uid);      // filled in before
    r->uid = 1000;
    if (r->state == CORE1_ROW_WAITS)
        r->state = CORE1_ROW_ASKS;
}
static void *noted;
static void place_kill(void *of) { noted = of; }
static void *looked_at;
static void place_look(void *of) { looked_at = of; }
static const core1_place_kind_t placed = { .name = "native", .entry = place_entry, .patience_s = 1, .program = true,
                                           .stops_by_cut = true, .cut = was_cut_of, .row = place_row, .kill = place_kill,
                                           .look = place_look };
static unsigned watched;
static void watch_(void *of) { CHECK(of); watched++; }
static const core1_place_kind_t served = { .name = "unpacking", .entry = place_entry, .patience_s = 1, .leaves = true,
                                           .cut = was_cut_of, .row = place_row, .watch = watch_ };
static uint32_t next_id = 500;
static const core1_kind_t staying = { KIND };
static const core1_kind_t script = { .name = "lua", .entry = entry, .patience_s = 10,
                                     .cut = was_cut, .detail = script_label, .row = script_row, .kill = kill_ };

static void begin(const core1_kind_t *k) {
    core1_mem_want_t want = {0};
    CHECK(core1_stack_take() && core1_memory_take(&want));
    CHECK(!core1_start(k, NULL));
    CHECK_EQ(core1_task.state, CORE1_START);
    CHECK(!leaves_told);                // only what is in a place leaves by its own code
    core1_task.state = CORE1_RUNNING;
    resets = rings = gives = 0;
    logged[0] = cut_text[0] = '\0';
}
// Something in a place; core 1 takes it on.
static core1_place_t *begin_kind(const core1_place_kind_t *k, const char *name, char *cut) {
    core1_mem_want_t want = {0};
    bool first = !core1_kind();
    core1_place_t *p = core1_place_take(&want);
    CHECK(p && core1_place_memory(p)->block);
    if (first) {
        resets = rings = gives = 0;
        logged[0] = '\0';
    }
    cut[0] = '\0';
    static uint32_t doubles[CORE1_DOUBLES_WORDS];
    if (k->doubles)
        p->doubles_kept = doubles;
    CHECK(!core1_place_start(p, &(core1_place_job_t){ .kind = k, .name = name, .id = next_id++, .of = cut }));
    CHECK_EQ(p->state, CORE1_START);
    CHECK(p->entry == k->entry && core1_places_on());
    CHECK_EQ(p->stack, core1_user_stack_low() + (uint32_t)(p - core1_place) * CORE1_PLACE_STACK);
    CHECK(!core1_place_out(p));
    CHECK(!p->stop && !p->mark && !told_to_leave);
    if (first) {
        CHECK_EQ(core1_task.state, CORE1_START);
        core1_task.state = CORE1_RUNNING;
    }
    p->state = CORE1_RUNNING;
    return p;
}
static core1_place_t *begin_place(const char *name, char *cut) { return begin_kind(&placed, name, cut); }
static void polls(unsigned ms) {        // core 0's loop, every 10 ms
    for (unsigned i = 0; i < ms; i += 10) {
        now += 10000;
        core1_poll();
    }
}
static void until_marked(const core1_place_t *p) {
    for (int i = 0; i < 200 && !p->mark; i++)
        polls(10);
    CHECK(p->mark);
}
static void until_marked_within(const core1_place_t *p, unsigned ms) {
    for (unsigned i = 0; i < ms && !p->mark; i += 10)
        polls(10);
    CHECK(p->mark);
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
    core1_place_t *p = begin_place("/prog", cut_text);
    polls(2000);
    CHECK(core1_running());
    core1_done_with(p);
    CHECK(!core1_running());            // though core 1's loop goes on
    CHECK_EQ(core1_place_seconds(p), 2);        // `ps` may still show it
    polls(100);
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    CHECK_EQ(gives, 0);                 // core 0 may still be at it
    core1_place_give(p);
    CHECK_EQ(gives, 1);
    CHECK_EQ(core1_task.state, CORE1_IDLE);     // at once: the next line of a script may want core 1
    CHECK_EQ(resets + rings, 0);
    begin(&staying);                    // the others keep theirs
    over();
    CHECK_EQ(resets, 1);
}

// `ps`: a task that is alone has its number, state and times from the runner; a place adds what its kind says.
TEST(the_list_of_what_runs) {
    core1_row_t r;
    CHECK(!core1_row(0, &r) && core1_kill(100));
    begin(&staying);
    CHECK(core1_row(0, &r));
    uint32_t first = r.id;
    CHECK(first >= 100 && !r.uid && !r.shell && !r.cpu_us && r.state == CORE1_ROW_RUNS && !strcmp(r.what, "native"));
    CHECK(!r.name_at && r.name_len == 6);
    CHECK(!core1_row(1, &r));
    CHECK(core1_kill(first) && !core1_task.stop);   // this kind has no way to stop
    now += 3000000;
    core1_sampled(10000);
    core1_sampled(10000);
    CHECK(core1_row(0, &r) && r.id == first && r.age_s == 3 && r.cpu_us == 20000);
    core1_pulse.waiting = CORE1_WAIT_CORE0;
    CHECK(core1_row(0, &r) && r.state == CORE1_ROW_WAITS);
    core1_pulse.waiting = CORE1_WAIT_LINE;      // its own word: it has no prompt
    CHECK(core1_row(0, &r) && r.state == CORE1_ROW_RUNS);
    core1_pulse.waiting = CORE1_WAIT_NONE;
    core1_task.stop = true;
    CHECK(core1_row(0, &r) && r.state == CORE1_ROW_STOPPING);
    core1_task.state = CORE1_DONE;
    CHECK(core1_row(0, &r) && r.state == CORE1_ROW_ENDS);
    over();
    CHECK(!core1_row(0, &r));
    begin(&script);                     // the next has another number, and none of the time
    CHECK(core1_row(0, &r) && r.id == first + 1 && !r.cpu_us && r.uid == 1000);
    CHECK(!core1_kill(r.id) && killed == r.id && !strcmp(core1_kill(7), "it goes on"));     // its kind's to do
    CHECK(!core1_row(1, &r));
    over();
    core1_place_t *p = begin_place("/prog", cut_text);
    CHECK(core1_row(0, &r) && r.uid == 1000 && r.state == CORE1_ROW_RUNS);
    uint32_t one = r.id;
    CHECK(!core1_row(1, &r));
    CHECK(!strcmp(core1_task_name(), "native"));
    core1_place_t *q = begin_place("/two", cut_text2);
    health_result_t h = {0};
    void *state = NULL;
    core1_check_step(&state, false, &h);
    CHECK(!strcmp(checked, "several programs"));
    q->waiting = CORE1_WAIT_CORE0;
    now += 2000000;
    CHECK(core1_row(1, &r) && r.id == one + 1 && r.state == CORE1_ROW_ASKS && r.age_s == 2 && !core1_row(2, &r));
    CHECK(core1_row(1, &r) && r.looks && !looked_at);               // ps asks for the look, a row alone doesn't
    core1_row_look(2);
    CHECK(!looked_at);
    core1_row_look(1);
    CHECK(looked_at == cut_text2);
    core1_row_look(0);
    CHECK(looked_at == cut_text);
    CHECK(core1_kill(one + 2) && !noted && !p->stop && !q->stop);       // nobody's number
    CHECK(!core1_kill(one + 1) && noted == cut_text2 && q->stop && !p->stop);
    CHECK(core1_row(1, &r) && r.state == CORE1_ROW_STOPPING);
    core1_done_with(p);
    CHECK(core1_row(0, &r) && r.id == one && r.state == CORE1_ROW_ENDS);
    core1_place_give(p);
    CHECK(core1_row(0, &r) && r.id == one + 1 && core1_kill(one));
    core1_check_step(&state, false, &h);
    CHECK(!strcmp(checked, "/two"));
    q->waiting = CORE1_WAIT_NONE;
    core1_done_with(q);
    core1_place_give(q);
    begin(&staying);                    // programs take theirs elsewhere
    CHECK(core1_row(0, &r) && r.id == first + 2);
    over();
}

TEST(a_stop_ignored_rings_once_and_the_program_is_named) {
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_place_stop(p);
    CHECK(p->stop && !core1_task.stop);
    CHECK_EQ(rings, 0);                 // alone, it finds the stop itself
    CHECK(strstr(core1_ready(&staying), "still stopping"));
    polls(900);
    CHECK(!p->mark);
    polls(150);
    CHECK(p->mark);
    CHECK_EQ(rings, 1);
    polls(30);
    CHECK_EQ(rings, 1);
    char why[160];
    core1_done_with(p);
    polls(300);
    core1_place_cut_text(p, why, sizeof why);
    CHECK(!strcmp(why, "/prog: stopped"));
    CHECK(strstr(logged, "/prog stopped: it made no call"));
    core1_place_give(p);
    CHECK_EQ(resets, 0);
    CHECK(!cut_text[0]);
    p = begin_place("/prog", cut_text); // the next one isn't marked, or rung for
    polls(1500);
    CHECK_EQ(rings, 0);
    core1_done_with(p);
    core1_place_give(p);
    CHECK_EQ(resets, 0);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

TEST(a_ring_not_answered_ends_in_a_reset) {
    core1_place_t *p = begin_place("/prog", cut_text), *q = begin_place("/two", cut_text2);
    CHECK(p != q);
    core1_place_stop(p);
    until_marked(p);
    polls(90);
    CHECK_EQ(resets, 0);
    polls(20);
    CHECK_EQ(resets, 1);
    CHECK(!core1_running());
    CHECK(strstr(logged, "/prog couldn't be taken off it"));
    CHECK(strstr(cut_text, "had to be reset") && strstr(cut_text2, "had to be reset"));     // both are told
    CHECK_EQ(gives, 0);                 // core 0 may still be in a request that reads their memory
    CHECK(!core1_place_take(&(core1_mem_want_t){0}));
    polls(300);
    CHECK_EQ(resets, 1);
    core1_place_give(q);
    CHECK_EQ(core1_task.state, CORE1_DONE);
    core1_place_give(p);
    CHECK_EQ(gives, 2);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// A flash write stops both for seconds: what core 0 didn't see counts little, and a program that is over isn't late.
TEST(a_long_pause_after_a_ring_is_no_reason) {
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_place_stop(p);
    until_marked(p);
    for (int i = 0; i < 3; i++) {
        now += 3000000;
        core1_poll();
    }
    CHECK_EQ(resets, 0);
    now += 3000000;
    core1_done_with(p);
    core1_poll();
    core1_place_give(p);
    CHECK_EQ(resets, 0);
}

TEST(a_reset_inside_a_lock_stops_the_board) {
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_place_stop(p);
    until_marked(p);
    lock_held = may_panic = true;
    if (!setjmp(panicked)) {
        polls(200);
        CHECK(!"no panic");
    }
    lock_held = may_panic = false;
    CHECK_EQ(resets, 1);
    core1_done_with(p);              // (the board would have restarted)
    core1_task.state = CORE1_DONE;
    core1_place_give(p);
}

// Two at once: each its own stop, end and memory.
TEST(one_of_two) {
    core1_place_t *p = begin_place("/prog", cut_text), *q = begin_place("/two", cut_text2);
    CHECK_EQ(rings, 1);                 // the second one's start
    core1_place_news(p);
    CHECK(p->news && rings == 1);       // it waits for nothing
    p->waiting = CORE1_WAIT_CORE0;
    core1_place_news(p);
    CHECK(p->news && !q->news && rings == 2);
    p->waiting = CORE1_WAIT_NONE;
    p->news = false;
    rings = 0;
    core1_place_stop(p);
    CHECK_EQ(rings, 1);                 // it may be waiting while the other one computes
    CHECK(!q->stop && !core1_places_stopping());
    CHECK(core1_places_ending() && !core1_places_refusal(false));     // another place is free
    until_marked(p);
    CHECK(!q->mark);
    core1_done_with(p);
    polls(2000);
    CHECK(core1_running() && !q->mark);
    core1_place_give(p);
    CHECK_EQ(gives, 1);
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    CHECK(!core1_places_ending() && !core1_places_refusal(false));
    p = begin_place("/three", cut_text);        // its place is free again
    CHECK(p && p != q);
    core1_done_with(p);
    core1_done_with(q);
    core1_place_give(q);
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    core1_place_give(p);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(resets, 0);
}

// What a program has beside its memory goes back after that, once, and not with the next one's.
static unsigned besides;
static void beside(void *of) {
    CHECK_EQ(gives, 1);
    *(core1_place_t **)of = NULL;
    besides++;
}

TEST(memory_beside_a_place) {
    besides = 0;
    core1_place_t *p = begin_place("/prog", cut_text), *of = p;
    core1_place_beside(p, beside, &of);
    core1_done_with(p);
    CHECK(!besides && of);
    core1_place_give(p);
    CHECK(besides == 1 && !of && gives == 1);
    p = begin_place("/prog", cut_text);
    core1_done_with(p);
    core1_place_give(p);
    CHECK(besides == 1 && gives == 1);        // begin_place() counts anew
}

// All places taken: no more, a stop is one's own, and the one that ended leaves room for another.
TEST(one_of_all) {
    core1_place_t *p[CORE1_PLACES];
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        CHECK(!core1_places_refusal(false));
        p[i] = begin_place("/prog", cut_text);
        for (unsigned k = 0; k < i; k++)
            CHECK(p[k] != p[i]);
    }
    CHECK(!core1_place_take(&(core1_mem_want_t){0}));
    CHECK(strstr(core1_places_refusal(false), "no place for another program"));
    CHECK(strstr(core1_places_refusal(true), "no place for another script"));
    core1_place_t *one = p[CORE1_PLACES / 2];
    core1_place_stop(one);
    CHECK(core1_places_ending() && strstr(core1_places_refusal(false), "still stopping a program"));
    until_marked(one);
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        CHECK(p[i] == one || (!p[i]->mark && !p[i]->stop));
    core1_done_with(one);
    core1_place_give(one);
    CHECK(!core1_places_refusal(false));
    CHECK(begin_place("/next", cut_text) == one);
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        CHECK_EQ(core1_task.state, CORE1_RUNNING);
        core1_done_with(p[i]);
        core1_place_give(p[i]);
    }
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(resets, 0);
}

// --- a place that is brought along ----------------------------------------------------------------------

static core1_place_t *begin_brought(char *cut) {
    core1_mem_want_t want = {.priv = 100, .block = 10};
    bool first = !core1_kind();
    CHECK(!core1_place_bring_refusal());
    core1_place_t *p = core1_place_bring(&want);
    CHECK(p && core1_place_memory(p)->block);
    const uint8_t *priv = core1_place_memory(p)->priv, *mine = core1_place_priv(p);
    CHECK((const uint8_t *)p >= priv && (const uint8_t *)(p + 1) <= mine);
    CHECK(mine + 100 <= priv + core1_place_memory(p)->priv_len);
    for (unsigned i = 0; i < 100; i++)
        CHECK_EQ(mine[i], 0);
    // The runner's stack: in there too, behind the record, and before what is the service's own.
    uint32_t low = (uint32_t)(uintptr_t)priv;
    CHECK(p->stack - low >= sizeof *p && p->stack + CORE1_PLACE_STACK <= (uint32_t)(uintptr_t)mine && p->stack % 8 == 0);
    if (first)
        resets = rings = gives = 0;
    cut[0] = '\0';
    CHECK(!core1_place_start(p, &(core1_place_job_t){ .kind = &served, .name = "unpacking", .id = next_id++, .of = cut }));
    CHECK(!core1_place_out(p) && !p->mark && !p->stop);
    if (first)
        core1_task.state = CORE1_RUNNING;
    p->state = CORE1_RUNNING;
    return p;
}

// Core 0's loop looks at it for as long as it runs, and not once it is to end.
TEST(a_service_is_watched) {
    core1_place_t *p = begin_brought(cut_text2);
    watched = 0;
    polls(20);
    CHECK(watched > 0);
    obeys = false;
    core1_place_end(p);                 // core 1 is slow to leave it
    CHECK(core1_place_running(p));
    unsigned was = watched;
    polls(5);
    CHECK_EQ(watched, was);
    core1_done_with(p);
    polls(5);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// Four of them beside four programs, and a fifth is refused. They take none of the programs' places.
TEST(services_bring_their_places) {
    core1_place_t *p[CORE1_PLACES], *s[CORE1_BROUGHT];
    core1_row_t r;
    obeys = true;
    for (unsigned i = 0; i < CORE1_BROUGHT; i++) {
        s[i] = begin_brought(cut_text2);
        CHECK(!core1_places_refusal(false));
    }
    CHECK(core1_place_bring_refusal() && !core1_place_bring(&(core1_mem_want_t){.priv = 1}));
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        p[i] = begin_place("/prog", cut_text);
    CHECK(core1_places_refusal(false));
    CHECK(core1_row(CORE1_PLACES + CORE1_BROUGHT - 1, &r) && !core1_row(CORE1_PLACES + CORE1_BROUGHT, &r));
    core1_place_end(s[1]);              // in the middle of the list
    CHECK_EQ(gives, 1);
    core1_place_end(s[3]);
    core1_place_end(s[0]);
    CHECK_EQ(gives, 3);
    CHECK(!core1_place_bring_refusal() && core1_places_refusal(false));
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        CHECK(core1_place_running(p[i]) && !p[i]->mark && !p[i]->stop);
        core1_done_with(p[i]);
        core1_place_give(p[i]);
    }
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    core1_place_end(s[2]);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(gives, CORE1_PLACES + CORE1_BROUGHT);
    CHECK_EQ(resets, 0);
    obeys = false;
}

// Core 1 needs longer than a moment: nobody waits, nothing is freed before it is out, and then the loop on core 0 does it.
TEST(a_service_slow_to_leave) {
    core1_place_t *p = begin_brought(cut_text2), *q = begin_brought(cut_text2);
    uint64_t t0 = now;
    core1_place_end(p);
    core1_place_end(q);
    CHECK(now - t0 < 5000 && p->mark && q->mark);
    p->state = CORE1_DONE;              // it says so, but its slot isn't empty yet
    core1_poll();
    CHECK_EQ(gives, 0);
    core1_done_with(p);
    core1_poll();
    CHECK_EQ(gives, 1);
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    core1_done_with(q);
    core1_poll();
    CHECK_EQ(gives, 2);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(resets, 0);
    // It never does: core 1 is reset, as for a program, and what is beside it is told.
    p = begin_brought(cut_text2);
    q = begin_place("/prog", cut_text);
    core1_place_end(p);
    CHECK(!q->mark && !cut_text[0]);
    polls(3000);
    CHECK_EQ(resets, 1);
    CHECK(strstr(logged, "core 1 was reset") && cut_text[0]);
    CHECK_EQ(gives, 1);                 // the service's
    CHECK(!core1_place_running(q));
    core1_place_give(q);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// `kill`, or a stop for the whole task: it doesn't look for itself, so it is taken off at once. Whose it is still has it.
TEST(a_service_is_stopped) {
    for (int all = 0; all < 2; all++) {
        core1_place_t *p = begin_brought(cut_text2);
        core1_row_t r;
        CHECK(core1_row(0, &r));
        if (all)
            core1_stop();
        else
            CHECK(!core1_kill(r.id));
        CHECK(p->mark && rings);
        core1_done_with(p);
        polls(50);
        CHECK_EQ(gives, 0);
        core1_place_end(p);
        CHECK_EQ(gives, 1);
        core1_poll();
        CHECK_EQ(core1_task.state, CORE1_IDLE);
    }
}

TEST(no_memory_for_a_service) {
    core1_mem_want_t want = {.priv = 100, .told = 50, .block = 10};
    polls(CORE1_PARK_S * 1000 + 1000);              // core 1 is parked, and its stack given back
    size_t parked = core1_place_bring_sram(&want);
    unsigned given = stack_gives;
    no_memory = true;
    CHECK(!core1_place_bring(&want) && !core1_kind());
    CHECK_EQ(stack_gives, given + 1);               // taken for this one, and not kept
    no_memory = false;
    core1_place_t *p = core1_place_bring(&want);    // one that never starts
    CHECK(p && !core1_place_running(p));
    CHECK(parked >= core1_place_bring_sram(&want));
    gives = 0;
    core1_place_give(p);
    CHECK_EQ(gives, 1);
    CHECK(!core1_kind() && !core1_place_bring_refusal());
}

// `kill` for all of it, as the commands that wipe the board use it: they call core1_poll() and nothing else.
TEST(a_stop_for_the_whole_task) {
    core1_place_t *p = begin_place("/prog", cut_text), *q = begin_place("/two", cut_text2);
    rings = 0;
    core1_stop();
    CHECK(p->stop && q->stop);
    CHECK_EQ(rings, 1);
    core1_done_with(p);
    CHECK(!core1_place_take(&(core1_mem_want_t){0}));   // nothing starts in it any more
    CHECK(strstr(core1_places_refusal(false), "still stopping"));
    until_marked(q);
    core1_done_with(q);
    core1_poll();
    CHECK_EQ(core1_task.state, CORE1_DONE);     // core 1 is out of its loop, with nothing collected yet
    CHECK_EQ(gives, 0);
    core1_place_give(p);
    core1_place_give(q);
    CHECK_EQ(gives, 2);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    CHECK_EQ(resets, 0);
}

TEST(a_loop_slow_to_leave) {
    loop_leaves = false;
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_done_with(p);
    core1_place_give(p);
    CHECK_EQ(core1_task.state, CORE1_RUNNING);
    CHECK(told_to_leave && core1_ready(&staying));
    CHECK(!core1_place_take(&(core1_mem_want_t){0}));
    core1_task.state = CORE1_DONE;
    core1_poll();
    CHECK_EQ(core1_task.state, CORE1_IDLE);
    loop_leaves = true;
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
    char why[160];                      // and of one in a place: the same words
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_done_with(p);
    core1_place_fault_text(p, &the_fault, why, sizeof why);
    CHECK(strstr(why, "/prog stopped: "));
    CHECK(logged[0]);
    core1_place_give(p);
    CHECK_EQ(resets, 0);
}

// A script's kind of place: it is told of a stop in its own memory too, and ends by its own code. The stop rule knows
// its prompt from core 0 and adds the progress it has counted itself.
static bool prompt_open;
static uint32_t own_beats;
static bool at_prompt_of(void *of) { CHECK(of == cut_text); return prompt_open; }
static uint32_t beats_of(void *of) { CHECK(of == cut_text); return own_beats; }
static const core1_place_kind_t stays = { .name = "lua", .entry = place_entry, .patience_s = 10, .stays = true, .doubles = true,
                                          .cut = was_cut_of, .row = place_row, .at_prompt = at_prompt_of, .beats = beats_of,
                                          .beat = "hooks" };

TEST(a_script_ends_without_a_reset_however_it_ends) {
    char why[160];
    volatile bool word = false;
    the_fault = (fault_info_t){ .cfsr = 0x82, .addr = 0x20000000, .program = true };
    for (int i = 0; i < 4; i++) {
        core1_place_t *p = begin_kind(&stays, "x.lua", cut_text);
        p->stop_word = &word;
        why[0] = '\0';
        if (i == 3) {
            core1_place_stop(p);
            CHECK(word && p->stop && rings == 1);       // told at once, though it is alone
            polls(9000);
            CHECK(!p->mark);
            until_marked(p);
        }
        core1_done_with(p);
        polls(100);
        if (i == 1) {
            core1_place_fault_text(p, &the_fault, why, sizeof why);
            CHECK(strstr(why, "x.lua stopped: bad memory access"));
            CHECK(strstr(logged, "CFSR 0x00000082 address 0x20000000; only the task was ended"));
        } else if (i == 2) {
            core1_place_bad_text(p, "it asked", why, sizeof why);
            CHECK(!strcmp(why, "x.lua stopped: it asked") && strstr(logged, "it asked; only the task was ended"));
        } else if (i == 3) {
            core1_place_cut_text(p, why, sizeof why);
            CHECK(strstr(why, "it ignored the stop, so it was cut off"));
            CHECK(strstr(logged, "x.lua ignored a stop for 10 s: it was cut off"));
        }
        core1_place_give(p);
        CHECK(!p->stop_word && gives == 1 && !resets);
        word = false;
    }
}

// Open without room for its state it would read another one's numbers; with room and closed, nobody would use that.
TEST(the_double_coprocessor_and_the_room_for_its_state_go_together) {
    core1_mem_want_t want = {0};
    uint32_t words[CORE1_DOUBLES_WORDS] = {0};
    core1_place_t *p = core1_place_take(&want);
    const char *why = core1_place_start(p, &(core1_place_job_t){ .kind = &stays, .name = "x.lua", .id = 1, .of = cut_text });
    CHECK(why && strstr(why, "coprocessor") && core1_place_out(p) && !core1_kind());
    p->doubles_kept = words;
    why = core1_place_start(p, &(core1_place_job_t){ .kind = &placed, .name = "x", .id = 1, .of = cut_text });
    CHECK(why && strstr(why, "coprocessor") && core1_place_out(p) && !core1_kind());
    core1_place_give(p);
    p = core1_place_take(&want);        // the next one in it doesn't inherit the room
    CHECK(p && !p->doubles_kept);
    core1_place_give(p);
}

TEST(a_script_that_stops_in_its_own_time) {
    volatile bool word = false;
    core1_place_t *p = begin_kind(&stays, "x.lua", cut_text);
    p->stop_word = &word;
    prompt_open = true;                 // at its prompt it isn't late
    p->waiting = CORE1_WAIT_LINE;
    core1_place_stop(p);
    polls(15000);
    CHECK(!p->mark && word);
    core1_place_stop_clear(p);          // the next line is not the one that was stopped
    CHECK(!word && !p->stop);
    p->waiting = CORE1_WAIT_NONE;
    prompt_open = false;
    core1_place_stop(p);
    for (int i = 0; i < 20; i++) {      // it goes on by its own count: not cut off yet
        own_beats++;
        polls(1000);
        if (p->mark)
            break;
    }
    CHECK(!p->mark);
    until_marked_within(p, 12000);
    uint32_t beats = 0;                 // alone, it is judged by its own count
    const char *beat = NULL;
    uint32_t run_s = 0;
    CHECK(core1_places_one(&beats, &beat, &run_s) && beats == own_beats && !strcmp(beat, "hooks") && run_s > 15);
    core1_place_t *q = begin_place("/prog", cut_text2);
    CHECK(!core1_places_one(&beats, &beat, &run_s));
    core1_done_with(q);
    core1_place_give(q);
    core1_done_with(p);
    CHECK(!core1_places_one(&beats, &beat, &run_s));
    core1_place_give(p);
    CHECK_EQ(resets, 0);
}

// What is said of a fault and of being cut off goes by the kind of what is in the place.
TEST(a_kind_that_is_no_program) {
    static const core1_place_kind_t firm = { .name = "lua", .entry = place_entry, .patience_s = 3, .row = place_row };
    char why[160];
    core1_place_t *p = begin_kind(&firm, "x.lua", cut_text), *q = begin_place("/prog", cut_text2);
    core1_place_stop(p);
    core1_place_stop(q);
    until_marked(q);
    CHECK(!p->mark);                    // each has its own patience
    core1_done_with(q);
    polls(1000);
    CHECK(!p->mark);
    until_marked(p);
    core1_done_with(p);
    core1_place_cut_text(p, why, sizeof why);
    CHECK(strstr(why, "it ignored the stop") && strstr(logged, "x.lua ignored a stop for 3 s"));
    core1_place_cut_text(q, why, sizeof why);
    CHECK(!strcmp(why, "/prog: stopped"));
    the_fault = (fault_info_t){ .cfsr = 0x82, .pc = 0x10000400, .addr = 0x20000000, .program = true };
    health_result_t h = {0};
    void *state = NULL;
    core1_place_fault_text(q, &the_fault, why, sizeof why);
    core1_check_step(&state, false, &h);
    health_status_t before = h.status;
    char text[sizeof h.text];
    snprintf(text, sizeof text, "%s", h.text);
    h = (health_result_t){0};
    core1_place_fault_text(p, &the_fault, why, sizeof why);
    core1_check_step(&state, false, &h);
    CHECK(h.status == HEALTH_WARN && strstr(h.text, "x.lua faulted at 0x10000400"));
    CHECK(before != HEALTH_WARN || strcmp(text, h.text));
    core1_place_give(p);
    core1_place_give(q);
}

// The places' stack is a smaller one: core 1 idle on the other's gets it, and gives it up again.
TEST(two_sizes_of_stack) {
    const size_t large = core1_mem_piece(CORE1_STACK), small = core1_mem_piece(CORE1_PLACES_STACK);
    begin(&script);
    over();
    begin(&script);                     // warm: the same
    CHECK_EQ(stack_asked, large);
    over();
    stack_gives = 0;
    unsigned before = resets_ever;
    core1_place_t *p = begin_place("/prog", cut_text);
    CHECK(stack_asked == small && stack_gives == 1);
    CHECK(resets_at_give == before + 1 && launched_after == before + 1);        // off it first, and up again on the new one
    CHECK_EQ(launched_with, CORE1_PLACES_STACK);
    core1_place_t *q = begin_place("/two", cut_text2);
    CHECK(core1_stack_take() && stack_asked == small && stack_gives == 1);      // in use: nobody takes it away
    CHECK(!core1_memory_take(&(core1_mem_want_t){0}));
    core1_done_with(p);
    core1_done_with(q);
    core1_place_give(p);
    core1_place_give(q);
    p = begin_place("/prog", cut_text);
    CHECK_EQ(stack_gives, 1);           // warm, too
    core1_done_with(p);
    core1_place_give(p);
    begin(&script);
    CHECK(stack_asked == large && stack_gives == 2 && resets_at_give == before + 2);
    CHECK_EQ(launched_with, CORE1_STACK);
    over();
}

TEST(how_deep_the_stack_is_used) {
    core1_place_t *p = begin_place("/prog", cut_text);
    uint32_t *at = (uint32_t *)(void *)stack;
    for (size_t i = 0; i < CORE1_PLACES_STACK / 4; i++)
        at[i] = 0x5a5aa5a5u;
    at[(2 * CORE1_PLACE_STACK - 600) / 4] = 0;          // the second place's, 600 bytes deep
    at[(CORE1_PLACES_STACK - 1000) / 4] = 0;            // the loop's, 1000
    core1_stack_use_t u = core1_stack_use();
    CHECK(u.place_peak == 600 && u.place_size == CORE1_PLACE_STACK && u.peak == 1000 && u.size == 4096);
    CHECK(!strcmp(u.kind, "native"));
    size_t size;
    CHECK(core1_stack_peak(&u, &size) == 600 && size == CORE1_PLACE_STACK);     // 29 % against 24
    u.peak = 1300;
    CHECK(core1_stack_peak(&u, &size) == 1300 && size == 4096);
    core1_done_with(p);
    core1_place_give(p);
    begin(&script);                     // no places: one part
    u = core1_stack_use();
    CHECK(!u.place_size && !u.place_peak && u.size == CORE1_STACK && !strcmp(u.kind, "lua"));
    core1_stack_peak(&u, &size);
    CHECK_EQ(size, CORE1_STACK);
    over();
}

// `kill` for all of core 1 between a place's memory and its start: it doesn't start.
TEST(a_stop_before_the_start) {
    core1_place_t *p = begin_place("/prog", cut_text);
    core1_place_t *q = core1_place_take(&(core1_mem_want_t){0});
    CHECK(q);
    core1_stop();
    const char *why = core1_place_start(q, &(core1_place_job_t){ .kind = &placed, .name = "/two", .id = next_id++, .of = cut_text2 });
    CHECK(why && strstr(why, "still stopping") && q->state == CORE1_IDLE);
    core1_place_give(q);
    core1_done_with(p);
    core1_place_give(p);
    if (core1_task.state == CORE1_DONE)
        core1_poll();
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// Its memory goes back once core 1's loop has nothing more to do with it, and not before.
TEST(done_but_still_in_its_slot) {
    core1_place_t *p = begin_place("/prog", cut_text);
    p->state = CORE1_DONE;
    CHECK(core1_place_running(p) && core1_running());
    core1_place_give(p);
    CHECK_EQ(gives, 0);
    CHECK(strstr(logged, "given back while it runs"));
    core1_done_with(p);
    CHECK(!core1_place_running(p));
    core1_place_give(p);
    CHECK_EQ(gives, 1);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// Core 1 was reset: its loop empties no slot any more. One that had ended wasn't cut off.
TEST(a_reset_empties_the_slots) {
    core1_place_t *p = begin_place("/prog", cut_text), *q = begin_place("/two", cut_text2);
    q->state = CORE1_DONE;
    core1_places_cut("because");
    CHECK(cut_text[0] && !cut_text2[0]);
    CHECK(!core1_place_running(p) && !core1_place_running(q) && p->state == CORE1_DONE);
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        CHECK(!core1_slot[i]);
    core1_task.state = CORE1_DONE;
    core1_place_give(p);
    core1_place_give(q);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// The fault handler has core 1 for good: what is in the places ends with it, and their memory can be freed.
TEST(a_fault_that_core_1_doesnt_leave) {
    core1_place_t *p = begin_place("/prog", cut_text), *q = begin_place("/two", cut_text2);
    the_fault = (fault_info_t){ .cfsr = 0x82, .addr = 0x20000000, .program = true };
    faulted = true;
    core1_poll();
    CHECK_EQ(resets, 1);
    CHECK(cut_text[0] && cut_text2[0]);
    CHECK(!core1_place_running(p) && !core1_place_running(q));
    core1_place_give(p);
    core1_place_give(q);
    CHECK_EQ(gives, 2);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// Core 1 doesn't come up: the place is as it was before, and the next start may work.
TEST(a_first_start_that_fails) {
    multicore_reset_core1();
    now += (uint64_t)CORE1_PARK_S * 1000000u;
    core1_poll();                       // parked: the next one launches core 1
    gives = 0;
    comes_up = false;
    core1_place_t *p = core1_place_take(&(core1_mem_want_t){0});
    CHECK(p);
    const char *why = core1_place_start(p, &(core1_place_job_t){ .kind = &placed, .name = "/prog", .id = next_id++, .of = cut_text });
    CHECK(why && strstr(why, "didn't start"));
    CHECK(p->state == CORE1_IDLE && !core1_place_running(p));
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        CHECK(!core1_slot[i]);
    core1_place_give(p);
    CHECK_EQ(gives, 1);
    comes_up = true;
    p = begin_place("/prog", cut_text);
    core1_done_with(p);
    core1_place_give(p);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

// How far core 1 looks: past the last one in use, and no further than it must once others have ended.
TEST(slots_to) {
    static core1_place_t a, b, c, d;
    CHECK(core1_place_put(&a) && core1_slots_to == 1);
    CHECK(core1_place_put(&b) && core1_place_put(&c) && core1_slots_to == 3);
    core1_done_with(&a);
    CHECK(core1_place_put(&d) && core1_slot[0] == &d && core1_slots_to == 3);   // below the last one
    core1_done_with(&c);
    core1_done_with(&d);
    CHECK(core1_place_put(&a) && core1_slot[0] == &a && core1_slots_to == 2);
    core1_done_with(&b);
    core1_done_with(&a);
    CHECK(core1_place_put(&a) && core1_slots_to == 1);
    core1_done_with(&a);
}

TEST(no_slot_left) {
    static core1_place_t others[CORE1_SLOTS];
    core1_place_t *p = begin_place("/prog", cut_text);
    unsigned n = 0;
    while (core1_place_put(&others[n]))
        n++;
    CHECK_EQ(n, CORE1_SLOTS - 1);
    CHECK_EQ(core1_slots_to, CORE1_SLOTS);
    core1_place_t *q = core1_place_take(&(core1_mem_want_t){0});
    const char *why = core1_place_start(q, &(core1_place_job_t){ .kind = &placed, .name = "/two", .id = next_id++, .of = cut_text2 });
    CHECK(why && strstr(why, "no turn") && q->state == CORE1_IDLE && !core1_place_running(q));
    core1_place_give(q);
    while (n--)
        core1_done_with(&others[n]);
    core1_done_with(p);
    core1_place_give(p);
    CHECK_EQ(core1_task.state, CORE1_IDLE);
}

TEST_MAIN(
    RUN(done_but_still_in_its_slot);
    RUN(a_reset_empties_the_slots);
    RUN(slots_to);
    RUN(no_slot_left);
    RUN(a_first_start_that_fails);
    RUN(a_fault_that_core_1_doesnt_leave);
    RUN(a_kind_that_is_no_program);
    RUN(two_sizes_of_stack);
    RUN(how_deep_the_stack_is_used);
    RUN(a_stop_before_the_start);
    RUN(a_script_ends_without_a_reset_however_it_ends);
    RUN(the_double_coprocessor_and_the_room_for_its_state_go_together);
    RUN(a_script_that_stops_in_its_own_time);
    RUN(boot_readies_the_ring);
    RUN(an_end_needs_no_reset);
    RUN(the_list_of_what_runs);
    RUN(a_stop_ignored_rings_once_and_the_program_is_named);
    RUN(a_ring_not_answered_ends_in_a_reset);
    RUN(a_long_pause_after_a_ring_is_no_reason);
    RUN(one_of_two);
    RUN(memory_beside_a_place);
    RUN(one_of_all);
    RUN(a_service_is_watched);
    RUN(services_bring_their_places);
    RUN(a_service_slow_to_leave);
    RUN(a_service_is_stopped);
    RUN(no_memory_for_a_service);
    RUN(a_stop_for_the_whole_task);
    RUN(a_loop_slow_to_leave);
    RUN(a_reset_inside_a_lock_stops_the_board);
    RUN(a_fault_of_a_kind_that_waits);
)
