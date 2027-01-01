// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/run_core1.c: core 1's side of a native program, from its start to its end, with real files
// (tests/data/native). The arena is at a 32-bit address, and its code region is read-only while core 1's
// side runs, as the MPU has it for the runner too: a write there ends the test. The program is a list of
// calls in place of core1_place_go(), core 0 a function called while core 1 waits. The turns are tests/qemu's.

#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "core/core1.h"
#include "core/core1_places.h"
#include "core/core1_tick.h"
#include "hardware/structs/sau.h"
#include "hardware/sync.h"
#include "native/run.h"
#include "pico/time.h"

#include "test.h"

#define BASE   0x11200000u
#define BYTES  (256 * 1024u)
#define DIRTY  0xa5

fake_sau_t fake_sau;
static bool faults_ok = true;
bool box_faults_ok(void) { return faults_ok; }
core1_pulse_t core1_pulse;
static core1_place_t place;
static uint32_t woken;                   // since the last answer
void loop_wake(uint32_t classes) { woken |= classes; }

// What the linker gives on a board. The routine isn't run from here: core1_place_go() calls it.
__asm__(".section native_fix,\"a\"\n.balign 32\n.space 60\n.global native_fix_back\nnative_fix_back: .short 0xdf00\n.short 0xde00\n.previous\n");
extern const uint8_t native_fix_back[];

static uint8_t *const arena = (uint8_t *)(uintptr_t)BASE;
static native_task_t t;
static native_aside_t aside;
static uint8_t file[16384];
static size_t file_len;

typedef struct {
    uint32_t number, a[4];
    bool lost;                          // its frame isn't in its own memory
    bool over_frame;                    // its answer is to go over its frame
    uint32_t says_at;                   // before the call it writes `says` there; 0: nothing
    sos_use_t says;
    uint32_t deep;                      // ... and a word so far down in its stack
} call_t;
static call_t calls[16];                // the program; answers[] is what each gave
static uint32_t answers[16];
static uint32_t returns[7];
static unsigned n_calls, entries, stop_at_entry;
static char printed[16384];
static size_t n_printed;
static bool core0_drains, core0_loads, stop_when_waiting, spoil;
static bool tty[3];
static unsigned leave_at;               // this entry ends it, and how
static box_back_t leave_how;
static uint32_t lost_at;                // where a lost frame is
static bool lost_whole;                 // ... as the chip writes one there: the program has a stack of its own
static bool code_apart;
static bool linked;                     // it has a library: link_fix() comes first
#ifdef SOS_SHARED_LIBS
static uint32_t linked_heap;             // ... and says that the heap begins here
#endif
static uint32_t first[4], first_r9, first_sp, first_pc;

static void code_may(int prot) {
    uint32_t len = (t.at.mem.code.end - BASE) & ~4095u;         // whole pages of it
    if (mprotect(arena, len, prot))
        abort();
}

static bool marks;                      // `printed` says where the other file begins: 1> and 2>

static void drain(void) {
    static bool was;
    if (marks && t.tail != t.head && (!n_printed || was != t.err)) {
        printed[n_printed++] = t.err ? '2' : '1';
        printed[n_printed++] = '>';
        was = t.err;
    }
    while (t.tail != t.head && n_printed < sizeof printed)
        printed[n_printed++] = aside.out[t.tail++ % NATIVE_OUT];
}

// Core 0's file calls: what was asked, and answers that say how much of `data` they fill.
static openfiles_req_t mails[16];
static uint32_t mail_woke[16];          // ... and what that woke the loop for
static uint8_t mail_data[SOS_IO_MAX];
static unsigned n_mails;
static openfiles_ans_t mail_answer;
static bool core0_answers;

static void answer_mail(void) {
    if (t.mail != NATIVE_ASKED || !core0_answers)
        return;
    CHECK_EQ(place.waiting, CORE1_WAIT_CORE0);
    mail_woke[n_mails % 16] = woken & (WAKE_CORE1 | WAKE_FILE_CALL);
    woken = 0;
    mails[n_mails++ % 16] = t.req;
    memcpy(mail_data, aside.data, sizeof mail_data);
    memset(aside.data, 0x3c, sizeof aside.data);
    t.ans = mail_answer;
    t.mail = NATIVE_ANSWERED;
}

void core0_turn(void) {
    static unsigned turns;
    if (++turns > 100000)
        abort();                        // it waits for something that never comes
    if (stop_when_waiting)
        place.stop = true;
    if (core0_drains)
        drain();
    answer_mail();
    if (!core0_loads || t.stage != NATIVE_READY)
        return;
    // Its data and stack are clear before anything of the file is in, and the rest is as the last one left it.
    const core1_span_t later = native_gap(&t.at, t.cleared);
    for (uint32_t at = t.at.mem.data.start; at < t.at.mem.data.end; at++)
        if (arena[at - BASE] != (at >= later.start && at < later.end ? DIRTY : 0))
            CHECK(!"dirty, or cleared too early");
    code_may(PROT_READ | PROT_WRITE);
    memset(arena, 0, t.at.mem.code.end - BASE);
    for (int i = 0; i < LOAD_PIECES; i++)
        memcpy(arena + (t.at.piece[i].to - BASE), file + t.at.piece[i].from, t.at.piece[i].len);
    if (spoil)                          // the dynamic section asks for a library
        arena[t.at.elf.base + t.at.elf.dynamic - BASE] = 1;
    code_may(PROT_READ);
    t.stage = NATIVE_LOADED;
}

// The clock, which goes on only in a sleep.
static uint64_t now;
static unsigned naps;
static uint64_t stop_at;                // a stop is asked then; 0: never
uint64_t time_us_64(void) { return now; }
static void nap(uint64_t until) {
    CHECK_EQ(place.waiting, CORE1_WAIT_SLEEP);
    naps++;
    now += until - now < CORE1_TICK_US ? until - now : CORE1_TICK_US;
    if (stop_at && now >= stop_at)
        place.stop = true;
}

// The other place's turn: here core 0's, or nobody's.
static unsigned pauses;
void core1_place_wait(core1_place_t *p, uint64_t until) {
    CHECK(p == &place && !core1_place_leaves(p));
    if (until == UINT64_MAX && p->waiting != CORE1_WAIT_SLEEP)
        core0_turn();
    else
        nap(until);
}
// The runner gives the others a turn after 64 KB of zeros at most: what the routine left in the stack goes in such steps.
static bool routine_fills, stop_in_stack, stop_while_opening;
static uint32_t stated_stack, filled_to, still_dirty;
static void look_at_stack(void) {
    if (!routine_fills || !entries)
        return;
    uint32_t n = 0;
    for (uint32_t at = t.at.stack_low; at < filled_to; at++)
        n += arena[at - BASE] == DIRTY;
    CHECK(still_dirty - n <= 64 * 1024u);
    still_dirty = n;
}
void core1_place_pause(core1_place_t *p) {
    pauses += p == &place;
    look_at_stack();
    if ((stop_in_stack && entries) || (stop_while_opening && entries > 1))
        place.stop = true;
}

static unsigned tables_changed, opened;     // ... and how often for more memory
static core1_span_t shut;               // what the program couldn't reach by the last table
void core1_place_table(core1_place_t *p) {
    const core1_span_t gap = t.at.mem.gap, data = t.at.mem.data;
    const bool two = gap.start < gap.end;
    CHECK(p == &place && p->table.n == (tables_changed ? 2u : 3u) + two);
    CHECK(tables_changed || t.stage == NATIVE_LOADED);     // where the code is may only be known then
    CHECK(p->table.at[0].start == t.at.mem.code.start && p->table.at[0].end == t.at.mem.code.end && !(p->table.may[0] & CORE1_MAY_WRITE));
    CHECK(p->table.at[1].start == data.start && p->table.at[1].end == (two ? gap.start : data.end) && !(p->table.may[1] & CORE1_MAY_RUN));
    CHECK(!two || (p->table.at[2].start == gap.end && p->table.at[2].end == data.end && p->table.may[2] == p->table.may[1]));
    if (tables_changed > 1) {           // what it opens is clear already, all the rest still shut
        opened++;
        CHECK(shut.start < shut.end && (!two || (gap.end == shut.end && gap.start > shut.start && (gap.start - shut.start) % 65536 == 0)));
        for (uint32_t at = shut.start; at < shut.end; at++)
            if (arena[at - BASE] != (two && at >= gap.start ? DIRTY : 0))
                CHECK(!"opened before it was clear, or cleared and not opened");
    }
    shut = gap;
    tables_changed++;
}

fault_info_t fault_taken(void);
static uint32_t fault_cfsr = 0x82;
fault_info_t fault_taken(void) { return (fault_info_t){ .cfsr = fault_cfsr, .addr = 0x20000000, .program = true }; }

box_back_t core1_place_go(core1_place_t *p, box_regs_t *r) {
    CHECK(p == &place && r == &t.regs);
    CHECK_EQ(r->psp % 8, 0);
    CHECK_EQ(p->waiting, CORE1_WAIT_NONE);
    CHECK_EQ(r->psplim, t.at.stack_low);
    uint32_t *frame = (uint32_t *)(uintptr_t)r->psp;
#ifdef SOS_SHARED_LIBS
    if (linked && !entries) {
        entries++;
        CHECK_EQ(frame[6], (uint32_t)(uintptr_t)link_fix & ~1u);
        link_fix_t *f = (link_fix_t *)(uintptr_t)frame[0];
        CHECK(f->n == 2 && f->heap == t.at.heap && t.at.mem.gap.start && f->heap_end == t.at.mem.gap.start);    // no further than it may go
        f->heap = linked_heap;
        frame[0] = LINK_DONE;
        return BOX_CALL;
    }
#endif
    if (entries++ == 0) {               // load_fix(), and the call it returns to
        CHECK_EQ(frame[6], (uint32_t)(uintptr_t)load_fix & ~1u);
        CHECK_EQ(frame[5], (uint32_t)(uintptr_t)native_fix_back | 1);
        const unsigned last = p->table.n - 1;
        CHECK(p->table.at[last].start == native_fix_at().start && p->table.at[last].end == native_fix_at().end);
        CHECK_EQ(tables_changed, 1);
        load_fix_t f;                   // its pointers are 32 bits long only on a board
        memcpy(&f, (void *)(uintptr_t)frame[0], sizeof f);
        frame[0] = (uint32_t)load_fix(&f);
        memcpy((void *)(uintptr_t)(r->psp + BOX_FRAME_BASIC), &f, sizeof f);
        if (routine_fills) {
            filled_to = r->psp;
            still_dirty = filled_to - t.at.stack_low;
            memset(arena + (t.at.stack_low - BASE), DIRTY, still_dirty);
        }
        return leave_at == 1 ? leave_how : BOX_CALL;
    }
    CHECK(tables_changed == 2 + opened && shut.start == t.at.mem.gap.start);    // the routine's region is gone, and the MPU knows
    unsigned i = entries - 2;
    if (!i) {
        look_at_stack();
        memcpy(first, frame, sizeof first);
        first_r9 = r->r4_r11[5];
        first_sp = r->psp + BOX_FRAME_BASIC;
        first_pc = frame[6];
        CHECK_EQ(frame[7], 1u << 24);
        for (int k = 0; k < 8; k++)
            CHECK(k == 5 || !r->r4_r11[k]);
        for (int k = 0; k < 16; k++)
            CHECK(!r->s16_s31[k]);
        for (uint32_t at = t.at.stack_low; at < r->psp; at++)
            if (arena[at - BASE])
                CHECK(!"the stack holds something");
    } else {
        answers[i - 1] = frame[0];
        if (t.use_at && calls[i - 1].says_at == t.use_at && calls[i - 1].number != SOS_CALL_HEAP)   // `ps` has it from then on
            CHECK(t.use.now == calls[i - 1].says.now && t.use.most == calls[i - 1].says.most && t.use.to == calls[i - 1].says.to);
        CHECK(!memcmp(returns, frame + 1, sizeof returns));     // r1 to xPSR as they were at the call
    }
    if (i >= n_calls) {
        CHECK(!"went on after its end");
        abort();
    }
    if (stop_at_entry == entries)
        place.stop = true;
    if (calls[i].says_at)
        memcpy(arena + (calls[i].says_at - BASE), &calls[i].says, sizeof calls[i].says);
    if (calls[i].deep)
        memset(arena + (t.at.stack_top - calls[i].deep - BASE), 1, 4);
    memcpy(frame, calls[i].a, sizeof calls[i].a);
    frame[4] = calls[i].number;
    if (calls[i].over_frame) {
        frame[0] = 3;
        frame[1] = r->psp;
        frame[2] = BOX_FRAME_BASIC;
    }
    memcpy(returns, frame + 1, sizeof returns);
    if (calls[i].lost) {
        r->psp = lost_at ? lost_at : BASE;      // in the code
        if (lost_whole)
            memmove((void *)(uintptr_t)r->psp, frame, BOX_FRAME_BASIC);
    }
    return leave_at == entries ? leave_how : BOX_CALL;
}

static native_end_t go(const char *name, const call_t *c, unsigned n) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", NATIVE_DATA, name);
    FILE *f = fopen(path, "rb");
    if (!f)
        abort();
    file_len = fread(file, 1, sizeof file, f);
    fclose(f);
    if (stated_stack) {                 // an ELF file's PT_GNU_STACK says so
        uint32_t at, type, found = 0;
        memcpy(&at, file + 28, sizeof at);
        for (unsigned i = 0; i < file[44]; i++, at += 32) {
            memcpy(&type, file + at, sizeof type);
            if (type == 0x6474e551u && ++found)
                memcpy(file + at + 20, &stated_stack, sizeof stated_stack);
        }
        CHECK_EQ(found, 1);
    }
    if (n)
        memcpy(calls, c, n * sizeof *c);
    n_calls = n;
    entries = 0;
    n_printed = 0;
    memset(&t, 0, sizeof t);
    memset(&aside, 0, sizeof aside);
    t.aside = &aside;
    aside.libs.n = linked;
    const char *why;
    uint32_t len, arch = load_more_at(file, file_len, &len, &why);
    // The arena starts where the code's region ends with a page: all of it can be protected.
    uint32_t at = BASE;
    for (int i = 0; i < 3; i++) {
        CHECK(arch && !load_layout(&t.at, file, file + arch, file_len, (core1_span_t){ at, BASE + BYTES }, 64));
        at = BASE + ((at - t.at.mem.code.end) & 4095u);
    }
    if (code_apart) {                   // its code first, a page free, and its arena
        uint32_t align, code = load_code(file, file + arch, file_len, &align);
        CHECK(code && !(BASE % align));
        CHECK(!load_layout_apart(&t.at, file, file + arch, file_len, BASE, (core1_span_t){ BASE + ((code + 8191) & ~4095u), BASE + BYTES }, 64));
    }
    CHECK(code_apart || (t.at.mem.code.end & 4095u) == (t.at.elf.two ? 4064u : 0));      // the data of tables-two.elf is 32 bytes past a multiple of 64
    t.cleared = native_first_clear(&t.at);
    shut = (core1_span_t){ 0 };
    opened = 0;
    t.argc = 3;
    t.argv = 0x1234;
    t.envp = 0x5678;
    code_may(PROT_READ | PROT_WRITE);
    memset(arena, DIRTY, BYTES);
    code_may(PROT_READ);
    memcpy(t.tty, tty, sizeof tty);
    place.arg = &t;
    place.waits = place.beats = 0;
    CHECK(box_regions_loading(&place.table, &t.at.mem));
    tables_changed = 0;
    native_entry(&place);
    code_may(PROT_READ | PROT_WRITE);
    place.stop = false;
    drain();
    return t.end;
}

static void fresh(void) {
    fake_sau = (fake_sau_t){ .ctrl = 1, .type = 8 };
    core0_loads = core0_drains = core0_answers = true;
    n_mails = 0;
    mail_answer = (openfiles_ans_t){ 0 };
    stop_when_waiting = spoil = routine_fills = stop_in_stack = false;
    stated_stack = 0;
    stop_at_entry = 0;
    now = 5000000;
    naps = 0;
    stop_at = 0;
    memset(tty, 0, sizeof tty);
}

#define EXIT(n) { .number = SOS_CALL_EXIT, .a = { n } }

TEST(a_run) {
    fresh();
    CHECK_EQ(go("tables.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_EXITED);
    CHECK_EQ(t.status, 7);
    CHECK_EQ(first[0], 3);
    CHECK_EQ(first[1], 0x1234);
    CHECK_EQ(first[2], 0x5678);
    CHECK(!first_r9);
    CHECK_EQ(first_sp, t.at.stack_top);
    CHECK_EQ(first_pc | 1, t.at.entry);
    CHECK_EQ(place.waiting, CORE1_WAIT_NONE);
    CHECK(place.waits > 0 && place.beats > 0 && pauses);        // for the stop rule, and the other place
    // In two parts: its r9 is what the routine found.
    CHECK_EQ(go("tables-two.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_EXITED);
    CHECK_EQ(t.status, 7);
    CHECK(t.at.elf.two && first_r9 > t.at.mem.data.start && first_r9 < t.at.heap && first_r9 % 4 == 0);
    CHECK_EQ(first_pc | 1, t.at.entry);
    for (int i = 0; i < 2; i++) {
        spoil = true;
        CHECK_EQ(go("tables-two.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_DAMAGED);
        CHECK_EQ(entries, 1);
        spoil = false;
        // Its code in memory of its own, which other copies of it use.
        code_apart = true;
        CHECK_EQ(go("tables-two.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_EXITED);
        CHECK(t.at.apart && first_r9 > t.at.mem.data.start && first_r9 < t.at.heap);
        CHECK_EQ(first_pc | 1, t.at.entry);
        CHECK_EQ(first_sp, t.at.stack_top);
        // A call that would write there, and one that reads there; and one with its stack there.
        CHECK_EQ(go("tables-two.elf", (call_t[]){ { .number = SOS_CALL_READ, .a = { 0, BASE + 64, 4 } }, EXIT(0) }, 2), NATIVE_EXITED);
        CHECK_EQ((int32_t)answers[0], -SOS_EFAULT);
        CHECK_EQ(go("tables-two.elf", (call_t[]){ { .number = SOS_CALL_WRITE, .a = { 1, BASE + 64, 4 } }, EXIT(0) }, 2), NATIVE_EXITED);
        CHECK_EQ(answers[0], 4);
        CHECK_EQ(go("tables-two.elf", (call_t[]){ { .number = SOS_CALL_WRITE, .a = { 1, BASE + 64, 4 }, .lost = true } }, 1), NATIVE_BAD_STACK);
        CHECK_EQ(go("tables-two.elf", (call_t[]){ { .number = SOS_CALL_WRITE, .a = { 1, t.at.mem.code.end, 4 } }, EXIT(0) }, 2), NATIVE_EXITED);
        CHECK_EQ((int32_t)answers[0], -SOS_EFAULT);     // between the two
    }
    code_apart = false;
}

// What it says of its output is kept with its status.
TEST(says_its_output_is_cut) {
    fresh();
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(1) }, 1), NATIVE_EXITED);
    CHECK(t.status == 1 && !t.output_cut);
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_OUTPUT_CUT }, EXIT(1) }, 2), NATIVE_EXITED);
    CHECK_EQ(answers[0], 0);
    CHECK(t.status == 1 && t.output_cut);
}

// A stack of the file's choice, which the routine may have written all over: zeros at the program's start, and a turn for
// the others after each step. A stop is taken between two.
TEST(large_stack) {
    static const uint32_t sizes[] = { 4096, 65536, 65544, 131072 + 8, 200001 };
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        fresh();
        routine_fills = true;
        stated_stack = sizes[i];
        CHECK_EQ(go("tables.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_EXITED);
        CHECK_EQ(t.status, 7);
        CHECK_EQ(t.at.stack_top - t.at.stack_low, (sizes[i] + 7) & ~7u);
        CHECK_EQ(still_dirty, 0);
    }
    stop_in_stack = true;
    CHECK_EQ(go("tables.elf", (call_t[]){ EXIT(7) }, 1), NATIVE_STOPPED);
    CHECK_EQ(entries, 1);
    CHECK(still_dirty > 0);
    fresh();
}

// Where the program that ran has its "hello\n".
static uint32_t hello_at(void) {
    const uint8_t *p = memmem(arena, t.at.mem.data.end - BASE, "hello\n", 6);
    CHECK(p);
    return p ? BASE + (uint32_t)(p - arena) : 0;
}

TEST(output) {
    fresh();
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);  // for the addresses
    uint32_t hello = hello_at(), big = t.at.heap;
    call_t c[] = {
        { .number = SOS_CALL_WRITE, .a = { 1, hello, 6 } },
        { .number = SOS_CALL_WRITE, .a = { 1, 0x20000000, 6 } },
        { .number = 99 },
        { .number = SOS_CALL_WRITE, .a = { 2, big, 10000 } },           // more than the ring, and cut
        EXIT(0),
    };
    CHECK_EQ(go("hello.elf", c, 5), NATIVE_EXITED);
    CHECK_EQ(answers[0], 6);
    CHECK_EQ(answers[1], (uint32_t)-SOS_EFAULT);
    CHECK_EQ(answers[2], (uint32_t)-SOS_ENOSYS);
    CHECK_EQ(answers[3], SOS_IO_MAX);
    CHECK_EQ(n_printed, 6 + SOS_IO_MAX);
    CHECK(!memcmp(printed, "hello\n", 6));
}

TEST(file_calls) {
    fresh();
    go("hello.elf", (call_t[]){ EXIT(0) }, 1);                           // for the addresses
    uint32_t hello = hello_at(), heap = t.at.heap;
    fresh();
    mail_answer = (openfiles_ans_t){ .value = 100, .len = 100 };
    call_t c[] = {
        { .number = SOS_CALL_OPEN, .a = { hello, 5, SOS_O_WRONLY } },   // an answer longer than it has room for
        { .number = SOS_CALL_READ, .a = { 3, heap, 100 } },
        { .number = SOS_CALL_READ, .a = { 3, heap + 200, 99 } },
        { .number = SOS_CALL_READ, .a = { 3, 0x20000000, 100 } },       // never asked
        { .number = SOS_CALL_LSEEK, .a = { 4, heap, SOS_SEEK_END } },
        { .number = SOS_CALL_RENAME, .a = { hello, 2, hello + 1, 4 } },
        EXIT(0),
    };
    CHECK_EQ(go("hello.elf", c, 7), NATIVE_EXITED);
    CHECK_EQ(n_mails, 5);
    CHECK_EQ(answers[0], (uint32_t)-SOS_EIO);
    CHECK_EQ(answers[1], 100);
    CHECK_EQ(answers[2], (uint32_t)-SOS_EIO);
    CHECK_EQ(answers[3], (uint32_t)-SOS_EFAULT);
    CHECK_EQ(mails[0].number, SOS_CALL_OPEN);
    CHECK_EQ(mails[0].arg[0], SOS_O_WRONLY);
    CHECK_EQ(mails[0].len, 5);
    CHECK_EQ(mails[3].arg[0], 4);
    CHECK_EQ(mails[3].arg[1], SOS_SEEK_END);
    CHECK(mails[3].arg[2] == 0x3c3c3c3c && mails[3].arg[3] == 0x3c3c3c3c);      // what the first read left
    CHECK_EQ(mails[4].arg[0], 2);
    CHECK_EQ(mails[4].len, 6);
    CHECK(!memcmp(mail_data, "heello", 6));             // two parts, one after the other
    for (uint32_t i = 0; i < 300; i++)                  // the answer went where it was wanted, and no further
        CHECK_EQ(arena[heap - BASE + i], i < 100 ? 0x3c : 0);
    CHECK_EQ(t.mail, NATIVE_NO_MAIL);
    for (unsigned i = 1; i < 5; i++)                    // (the first has the start's wakes too)
        CHECK_EQ(mail_woke[i], WAKE_FILE_CALL);
    // What a shell, a screen or a connection has a part in wakes as everything else of core 1's.
    fresh();
    mail_answer = (openfiles_ans_t){ .value = 0 };
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_FSYNC, .a = { 3 } }, { .number = SOS_CALL_READ, .a = { 0, heap, 1 } },
                                         { .number = SOS_CALL_CLOSE, .a = { SOS_CONN_FIRST } }, { .number = SOS_CALL_SCREEN_CLOSE }, EXIT(0) }, 5),
             NATIVE_EXITED);
    CHECK_EQ(n_mails, 4);
    CHECK_EQ(mail_woke[1] | mail_woke[2] | mail_woke[3], WAKE_CORE1);
    // Less than it has room for: the rest isn't touched.
    fresh();
    mail_answer = (openfiles_ans_t){ .value = 10, .len = 10 };
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_READ, .a = { 3, heap, 100 } }, EXIT(0) }, 2),
             NATIVE_EXITED);
    CHECK_EQ(answers[0], 10);
    for (uint32_t i = 0; i < 100; i++)
        CHECK_EQ(arena[heap - BASE + i], i < 10 ? 0x3c : 0);
    // Over the registers it returns with: they are as they were, but for the answer in r0.
    fresh();
    mail_answer = (openfiles_ans_t){ .value = 32, .len = 32 };
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_READ, .over_frame = true }, EXIT(0) }, 2), NATIVE_EXITED);
    CHECK_EQ(answers[0], 32);
    CHECK_EQ(n_mails, 1);
    // An error's answer brings nothing.
    fresh();
    mail_answer = (openfiles_ans_t){ .value = -SOS_ENOENT };
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_READ, .a = { 3, heap, 100 } }, EXIT(0) }, 2),
             NATIVE_EXITED);
    CHECK_EQ(answers[0], (uint32_t)-SOS_ENOENT);
    CHECK_EQ(arena[heap - BASE], 0);
    // A stop while core 0 is at it.
    fresh();
    core0_answers = false;
    stop_at_entry = 2;
    CHECK_EQ(go("hello.elf", c, 1), NATIVE_STOPPED);
    CHECK_EQ(t.mail, NATIVE_ASKED);
    CHECK_EQ(entries, 2);
}

TEST(stops) {
    fresh();
    stop_when_waiting = true;           // while it waits for the file
    core0_loads = false;
    CHECK_EQ(go("hello.elf", NULL, 0), NATIVE_STOPPED);
    CHECK_EQ(entries, 0);
    fresh();
    place.stop = true;             // while it clears
    CHECK_EQ(go("hello.elf", NULL, 0), NATIVE_STOPPED);
    CHECK_EQ(t.stage, NATIVE_CLEARING);
    fresh();
    stop_at_entry = 3;                  // at a call: its answer isn't seen any more
    call_t c[] = { { .number = 99 }, { .number = 99 }, { .number = 99 } };
    CHECK_EQ(go("hello.elf", c, 3), NATIVE_STOPPED);
    CHECK_EQ(entries, 3);
    fresh();                            // while it waits for room
    core0_drains = false;
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);
    call_t w[] = { { .number = SOS_CALL_WRITE, .a = { 1, t.at.heap, 4096 } } };
    // The wait for the file must not be the one that is stopped.
    stop_at_entry = 2;
    CHECK_EQ(go("hello.elf", w, 1), NATIVE_STOPPED);
    CHECK_EQ(t.head, NATIVE_OUT);
}

// What goes to file 1 and to file 2 is never in `out` together, and comes in the order it was written.
TEST(two_files_of_output) {
    fresh();
    marks = true;
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);
    const uint32_t heap = t.at.heap;
    fresh();
    n_printed = 0;
    call_t c[] = { { .number = SOS_CALL_WRITE, .a = { 1, heap, 3 } }, { .number = SOS_CALL_WRITE, .a = { 1, heap, 1 } },
                   { .number = SOS_CALL_WRITE, .a = { 2, heap, 2 } }, { .number = SOS_CALL_WRITE, .a = { 1, heap, 1 } },
                   EXIT(0) };
    CHECK_EQ(go("hello.elf", c, 5), NATIVE_EXITED);
    drain();
    CHECK(n_printed == 13 && !memcmp(printed, "1>", 2) && !memcmp(printed + 6, "2>", 2) && !memcmp(printed + 10, "1>", 2));
    CHECK_EQ(answers[2], 2);
    marks = false;
}

TEST(damage) {
    fresh();
    spoil = true;                       // found by load_fix(): the program never starts
    CHECK_EQ(go("tables.elf", NULL, 0), NATIVE_DAMAGED);
    CHECK_EQ(entries, 1);
    fresh();
    call_t lost[] = { { .number = SOS_CALL_EXIT, .lost = true } };
    CHECK_EQ(go("hello.elf", lost, 1), NATIVE_BAD_STACK);
    // The chip's attribution unit, open or with a region beyond the boot ROM.
    faults_ok = false;
    CHECK_EQ(go("hello.elf", NULL, 0), NATIVE_BAD_CHIP);
    faults_ok = true;
    fake_sau.ctrl = M33_SAU_CTRL_ALLNS_BITS;
    CHECK_EQ(go("hello.elf", NULL, 0), NATIVE_BAD_CHIP);
    fresh();
    fake_sau.rlar = 0x8000 | M33_SAU_RLAR_ENABLE_BITS;
    CHECK_EQ(go("hello.elf", NULL, 0), NATIVE_BAD_CHIP);
    fake_sau.rlar = 0x7fe0 | M33_SAU_RLAR_ENABLE_BITS;
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);
}

// A fault or a cut at its start or later: over at once, whatever its registers say, and its call isn't served.
TEST(left_without_a_call) {
    call_t c[] = { { .number = SOS_CALL_WRITE, .a = { 1, 0, 0 } }, { .number = SOS_CALL_WRITE, .a = { 1, 0, 0 }, .lost = true } };
    for (leave_at = 1; leave_at <= 3; leave_at++) {
        leave_how = BOX_FAULT;
        CHECK_EQ(go("hello.elf", c, 2), NATIVE_FAULTED);
        CHECK_EQ(entries, leave_at);
        CHECK(t.fault.program && t.fault.cfsr == 0x82 && t.fault.addr == 0x20000000);
        leave_how = BOX_LOOK;
        CHECK_EQ(go("hello.elf", c, 2), NATIVE_CUT);
        CHECK_EQ(entries, leave_at);
        CHECK(!t.fault.cfsr);
    }
    leave_at = 0;
}

static void map_arena(void) {
    if (mmap(arena, BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) !=
        arena) {
        perror("the arena's address");
        exit(1);
    }
}

TEST(clock_and_terminal) {
    fresh();
    go("hello.elf", (call_t[]){ EXIT(0) }, 1);                           // for the address
    uint32_t heap = t.at.heap;
    fresh();
    tty[1] = tty[2] = true;
    static const uint32_t FILES[] = { 0, 1, 2, 3, 0xffffffff };
    call_t c[9];
    for (int i = 0; i < 5; i++)
        c[i] = (call_t){ .number = SOS_CALL_ISATTY, .a = { FILES[i] } };
    c[5] = (call_t){ .number = SOS_CALL_CLOCK, .a = { heap } };
    c[6] = (call_t){ .number = SOS_CALL_CLOCK, .a = { 0x20000000 } };
    c[7] = (call_t){ .number = SOS_CALL_HEAP, .a = { heap + 8 } };
    c[8] = (call_t)EXIT(0);
    CHECK_EQ(go("hello.elf", c, 9), NATIVE_EXITED);
    for (int i = 0; i < 5; i++)
        CHECK_EQ(answers[i], i == 1 || i == 2);
    CHECK_EQ(answers[5], 0);
    CHECK_EQ((int32_t)answers[6], -SOS_EFAULT);
    int64_t got;
    memcpy(&got, arena + heap - BASE, sizeof got);
    CHECK_EQ(got, 5000000);
    uint32_t room[2];
    memcpy(room, arena + heap + 8 - BASE, sizeof room);
    CHECK(room[0] == heap && room[1] == t.at.stack_low && room[0] < room[1]);
    CHECK_EQ(n_mails, 0);               // core 0 has no part in it
}

TEST(sleeps) {
    fresh();
    CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_SLEEP, .a = { 120000 } },
                                        { .number = SOS_CALL_SLEEP }, EXIT(0) }, 3), NATIVE_EXITED);
    CHECK_EQ(answers[0], 0);
    CHECK_EQ(answers[1], 0);
    CHECK_EQ(now, 5120000);
    CHECK_EQ(naps, 3);
    // The high word counts, the longest one doesn't wrap, and a stop ends either.
    static const uint32_t LONG[][2] = { { 0, 1 }, { 0xffffffff, 0xffffffff } };
    for (int i = 0; i < 2; i++) {
        fresh();
        stop_at = 5000000 + 10 * CORE1_TICK_US;
        CHECK_EQ(go("hello.elf", (call_t[]){ { .number = SOS_CALL_SLEEP, .a = { LONG[i][0], LONG[i][1] } }, EXIT(0) }, 2),
                 NATIVE_STOPPED);
        CHECK_EQ(now, stop_at);
    }
}

// What the program says it uses, copied at each call and at its end, and how deep its stack went.
TEST(what_it_uses) {
    for (int apart = 0; apart < 2; apart++) {
        const char *name = apart ? "tables-two.elf" : "hello.elf";
        code_apart = apart;
        fresh();
        CHECK_EQ(go(name, (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);    // where its memory is
        const uint32_t at = t.at.heap & ~7u, to = at + 64, end = t.at.mem.data.end, stack = t.at.stack_top - t.at.stack_low;
        CHECK(!t.use_at && !t.use.to && !t.stack_used);
#define HEAP(use, size) { .number = SOS_CALL_HEAP, .a = { to, (use), (size) }, .says_at = at, .says = { 1, 2, 3 } }
        // At the last call before one that leaves it there, and then at the end, which no call comes before.
        for (int how = 0; how < 4; how++) {
            fresh();
            leave_at = how ? 4 : 0;
            leave_how = how == 1 ? BOX_LOOK : BOX_FAULT;
            fault_cfsr = how == 3 ? CFSR_STKOF : 0x82;
            CHECK_EQ(go(name, (call_t[]){ HEAP(at, 12), { .number = SOS_CALL_ISATTY, .says_at = at, .says = { 40, 50, to }, .deep = 400 },
                                          { .number = SOS_CALL_EXIT, .says_at = at, .says = { 7, 90, to + 8 }, .deep = 1000 } }, 3),
                     how == 0 ? NATIVE_EXITED : how == 1 ? NATIVE_CUT : NATIVE_FAULTED);
            CHECK(t.use_at == at && t.use.now == 7 && t.use.most == 90 && t.use.to == to + 8);
            CHECK_EQ(t.stack_used, how == 3 ? stack : 1000);
            CHECK(!answers[0] && *(uint32_t *)(void *)(arena + (to - BASE)) == t.at.heap);
        }
        leave_at = 0;
        fault_cfsr = 0x82;
        // Not in memory that it may write, not whole, not at a word's address, not of that size: as if it had said nothing.
        const struct { uint32_t at, n; } bad[] = { { t.at.mem.code.start, 12 }, { t.at.mem.code.end - 12, 12 }, { end - 8, 12 }, { end, 12 }, { at + 1, 12 },
                                                   { at + 2, 12 }, { at, 0 }, { at, 8 }, { at, 16 }, { at, 0xffffffff }, { 0, 12 }, { 0xfffffffc, 12 }, { 0x20000000, 12 } };
        for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
            fresh();
            CHECK_EQ(go(name, (call_t[]){ HEAP(bad[i].at, bad[i].n), EXIT(0) }, 2), NATIVE_EXITED);
            CHECK(!answers[0] && !t.use_at && !t.use.to && !t.stack_used);
        }
        // Another place later; a bad one after a good one changes nothing.
        fresh();
        CHECK_EQ(go(name, (call_t[]){ HEAP(at, 12), HEAP(at + 16, 12), HEAP(3, 12), { .number = SOS_CALL_EXIT, .says_at = at + 16, .says = { 4, 5, 6 } } }, 4), NATIVE_EXITED);
        CHECK(t.use_at == at + 16 && t.use.now == 4 && t.use.most == 5 && t.use.to == 6);
    }
    code_apart = false;
}

// Its memory is cleared as far as it asks: a gap that it can't touch before its stack, which only gets smaller, and zeros before
// it does (core1_place_table() looks at each byte).
TEST(clears_as_it_is_asked) {
    for (int apart = 0; apart < 2; apart++) {
        const char *name = apart ? "tables-two.elf" : "hello.elf";
        code_apart = apart;
        fresh();
        CHECK_EQ(go(name, (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);
        const uint32_t heap = t.at.heap, low = t.at.stack_low, c = t.at.mem.gap.start, end = t.at.mem.gap.end, to = (heap + 7) & ~7u;
        CHECK(c >= heap + 65536 && c < heap + 65536 + 32 && c % 32 == 0 && end <= low && low - end < 32 && end - c > 65536 && end - c < 3 * 65536);
        CHECK(!opened && tables_changed == 2);
#define ASKS { .number = SOS_CALL_HEAP, .a = { to, 0, 0, SOS_HEAP_ASKS } }
#define TO(at) { .number = SOS_CALL_HEAP_TO, .a = { (at) } }
        // Each call with an address in the gap is refused until it is open; what lies across its start too.
        fresh();
        core0_answers = true;
        CHECK_EQ(go(name, (call_t[]){ ASKS, { .number = SOS_CALL_CLOCK, .a = { c - 8 } }, { .number = SOS_CALL_CLOCK, .a = { c } }, { .number = SOS_CALL_CLOCK, .a = { c - 4 } },
                                      { .number = SOS_CALL_CLOCK, .a = { end - 4 } }, { .number = SOS_CALL_WRITE, .a = { 1, c - 1, 2 } }, TO(c), TO(c + 1), { .number = SOS_CALL_CLOCK, .a = { c } },
                                      { .number = SOS_CALL_CLOCK, .a = { c + 65536 - 4 } }, TO(c + 65536), TO(heap), TO(0), EXIT(0) }, 14), NATIVE_EXITED);
        CHECK(answers[0] == c && !answers[1] && *(uint32_t *)(void *)(arena + (to - BASE)) == heap && *(uint32_t *)(void *)(arena + (to + 4 - BASE)) == low);
        for (int i = 2; i < 6; i++)
            CHECK_EQ((int32_t)answers[i], -SOS_EFAULT);
        CHECK(answers[6] == c && answers[7] == c + 65536 && !answers[8] && (int32_t)answers[9] == -SOS_EFAULT);
        CHECK(answers[10] == c + 65536 && answers[11] == c + 65536 && answers[12] == c + 65536 && opened == 1);
        // To the end: all of it in one piece, the stack's bytes before its region's line too. Not behind it.
        const uint32_t all[] = { low, end, end - 1, c + 2 * 65536 + 1 };
        for (int i = 0; i < 4; i++) {
            fresh();
            CHECK_EQ(go(name, (call_t[]){ ASKS, TO(low + 1), TO(0xffffffff), TO(0x20000000), TO(all[i]), TO(low), { .number = SOS_CALL_CLOCK, .a = { end - 4 } }, EXIT(0) }, 8), NATIVE_EXITED);
            for (int k = 1; k < 4; k++)
                CHECK_EQ((int32_t)answers[k], -SOS_ENOMEM);
            CHECK_EQ(t.refused, 0xffffffff);    // the highest, not the last
            CHECK(answers[4] == low && answers[5] == low && !answers[6] && opened == 1 && !t.at.mem.gap.end);
        }
        fresh();
        CHECK_EQ(go(name, (call_t[]){ ASKS, TO(low + 9), TO(low + 1), TO(low), TO(heap), TO(0), EXIT(0) }, 7), NATIVE_EXITED);
        CHECK_EQ(t.refused, low + 9);
        fresh();
        CHECK_EQ(go(name, (call_t[]){ ASKS, TO(low), TO(0), EXIT(0) }, 4), NATIVE_EXITED);
        CHECK_EQ(t.refused, 0);
        // One that says nothing of it, or something else, has all of it from then on; what it says later changes nothing.
        static const uint32_t OTHER[] = { 0, 1, SOS_HEAP_ASKS + 1, SOS_HEAP_ASKS ^ 0x80000000u, 0x11202000, 0xffffffff };
        for (unsigned i = 0; i < sizeof OTHER / sizeof *OTHER; i++) {
            fresh();
            CHECK_EQ(go(name, (call_t[]){ { .number = SOS_CALL_HEAP, .a = { to, 0, 0, OTHER[i] } }, { .number = SOS_CALL_CLOCK, .a = { c } }, ASKS, TO(low), EXIT(0) }, 5), NATIVE_EXITED);
            CHECK(!answers[0] && !answers[1] && answers[2] == low && answers[3] == low && opened == 1);
        }
        // Its use, kept in the gap: not read; and a frame there is none.
        fresh();
        CHECK_EQ(go(name, (call_t[]){ { .number = SOS_CALL_HEAP, .a = { to, c, 12, SOS_HEAP_ASKS } }, EXIT(0) }, 2), NATIVE_EXITED);
        CHECK(!t.use_at);
        const uint32_t lost[] = { BASE, c, end - 32, c - 8, end - 8 };
        for (unsigned i = 0; i < sizeof lost / sizeof *lost; i++) {
            fresh();
            lost_at = lost[i];
            CHECK_EQ(go(name, (call_t[]){ { .number = SOS_CALL_ISATTY, .lost = true }, EXIT(0) }, 2), NATIVE_BAD_STACK);
        }
        // Elsewhere in its memory one is taken, and where the gap was once that is open: it goes on there.
        lost_whole = true;
        const uint32_t there[] = { (heap + 7) & ~7u, c - BOX_FRAME_BASIC, end & ~7u, c };
        for (unsigned i = 0; i < sizeof there / sizeof *there; i++) {
            fresh();
            lost_at = there[i];
            CHECK_EQ(go(name, (call_t[]){ i == 3 ? (call_t)TO(c + 1) : (call_t){ .number = SOS_CALL_ISATTY }, { .number = SOS_CALL_ISATTY, .lost = true }, EXIT(7) }, 3), NATIVE_EXITED);
            CHECK_EQ(t.status, 7);
        }
        lost_at = 0;
        lost_whole = false;
        // A stop while it clears: it never gets there.
        for (int old = 0; old < 2; old++) {
            fresh();
            stop_while_opening = true;
            CHECK_EQ(go(name, (call_t[]){ old ? (call_t){ .number = SOS_CALL_HEAP, .a = { to } } : (call_t)TO(low), EXIT(0) }, 2), NATIVE_STOPPED);
            CHECK(!opened && t.at.mem.gap.start == c && entries == 2);
            stop_while_opening = false;
        }
    }
    code_apart = false;
}

// How far, for a layout: 64 KB behind the data, a multiple of 32, or all of it where the gap would be none.
#ifdef SOS_SHARED_LIBS
// Where the linker says that the heap begins: behind the data, and not in what isn't cleared.
TEST(the_linkers_heap) {
    fresh();
    CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(0) }, 1), NATIVE_EXITED);
    const uint32_t heap = t.at.heap, c = t.at.mem.gap.start;
    const struct { uint32_t at; bool good; } WHERE[] = { { heap, true }, { heap + 8, true }, { c - 8, true }, { c, true }, { c + 8, false }, { t.at.stack_low & ~7u, false },
                                                         { heap - 8, false }, { heap + 4, false }, { 0, false }, { 0xfffffff8, false } };
    linked = true;
    for (unsigned i = 0; i < sizeof WHERE / sizeof *WHERE; i++) {
        fresh();
        linked_heap = WHERE[i].at;
        CHECK_EQ(go("hello.elf", (call_t[]){ EXIT(3) }, 1), WHERE[i].good ? NATIVE_EXITED : NATIVE_DAMAGED);
        CHECK(!WHERE[i].good || (t.status == 3 && t.at.heap == linked_heap));
    }
    linked = false;
}
#endif

TEST(how_far_it_is_cleared_first) {
    load_t l = { .mem.data = { 0x11200000, 0x11300000 }, .heap = 0x11200008, .stack_low = 0x112f7fc8, .stack_top = 0x112fffc8 };
    CHECK_EQ(native_first_clear(&l), 0x11210020);
    core1_span_t gap = native_gap(&l, native_first_clear(&l));
    CHECK(gap.start == 0x11210020 && gap.end == 0x112f7fc0);
    l.heap = 0x112e7fa0;
    CHECK_EQ(native_first_clear(&l), 0x112f7fa0);           // 32 bytes of a gap
    for (l.heap = 0x112e7fa1; l.heap <= l.stack_low; l.heap += 31) {
        CHECK_EQ(native_first_clear(&l), 0x11300000);
        gap = native_gap(&l, native_first_clear(&l));
        CHECK(!gap.start && !gap.end);
    }
}

// The look at a stack by itself: nothing used, its first and its last word, and one too large to look at.
TEST(how_deep_a_stack_is) {
    code_may(PROT_READ | PROT_WRITE);
    load_t l = { .stack_low = BASE + 4096, .stack_top = BASE + 4096 + NATIVE_STACK_LOOK };
    memset(arena, 0, BYTES);
    arena[4095] = 1;
    arena[4096 + NATIVE_STACK_LOOK] = 1;                        // beside it
    CHECK_EQ(native_stack_used(&l, 0), 0);
    arena[4096 + NATIVE_STACK_LOOK - 1] = 1;
    CHECK_EQ(native_stack_used(&l, 0), 4);
    arena[4096 + 3] = 1;
    CHECK_EQ(native_stack_used(&l, 0), NATIVE_STACK_LOOK);
    l.stack_top += 8;
    CHECK_EQ(native_stack_used(&l, l.stack_top - 300), 300);
    CHECK_EQ(native_stack_used(&l, 0), 0);
}

TEST_MAIN(
    map_arena();
    RUN(what_it_uses);
    RUN(clears_as_it_is_asked);
#ifdef SOS_SHARED_LIBS
    RUN(the_linkers_heap);
#endif
    RUN(how_far_it_is_cleared_first);
    RUN(how_deep_a_stack_is);
    RUN(a_run);
    RUN(says_its_output_is_cut);
    RUN(large_stack);
    RUN(output);
    RUN(file_calls);
    RUN(stops);
    RUN(two_files_of_output);
    RUN(damage);
    RUN(clock_and_terminal);
    RUN(sleeps);
    RUN(left_without_a_call);
)
