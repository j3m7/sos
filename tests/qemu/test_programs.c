// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Whole programs from their files (run.sh builds them, and names each <what>.<how it was made>): laid out, their addresses put
// in and run by core 1's side as it is (src/native/run_core1.c), in regions of their own on QEMU's Cortex-M33. Those of sdk/tests/hostile
// must be stopped as their first lines say, in every format alike. Core 0 is a function here, called while core 1 waits.

#include <string.h>

#include "core/core1_box.h"
#include "core/core1_places.h"
#include "core/fault.h"
#include "core/mpu.h"
#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "machine.h"
#include "native/load_lib.h"
#include "native/run.h"

#define NUM(p) ((uint32_t)(uintptr_t)(p))
#define ARENA  0x70004000u              // the board's DDR memory, as the RP2350's PSRAM: outside SRAM
#define ASIDE  (ARENA - ((sizeof(native_aside_t) + 31) & ~31u))    // right below, as on the board (core/core1_mem.h)
#include "../../sdk/tests/hostile/record_size.h"
_Static_assert(ARENA - ASIDE == RECORD_BYTES, "as the hostile programs have it");
#define BYTES  (is(prog->name, "dirty") ? 3u << 20 : 256u << 10)     // `dirty` has 1.6 MB of its own
#define CODE   0x70800000u              // code in memory of its own, for several copies of a program
#define LIBS   0x70900000u              // the libraries' code
#define ANY    0xffffffffu
#define RECORD 0xfffffffeu
#define LIBRARY 0xfffffffdu
#define GAP    0xfffffffcu

typedef struct {
    const char *name;
    const uint8_t *from, *end;
} program_t;
static bool is(const char *file, const char *name) {
    size_t n = strlen(name);
    return !strncmp(file, name, n) && file[n] == '.';
}
static bool has_libs(const char *file) { return !strcmp(file + strlen(file) - 5, ".libs"); }
extern const uint8_t lib_two[], lib_two_end[], lib_one[], lib_one_end[];    // in the order in which those programs name them
extern const program_t programs[], programs_end[];      // the list run.sh makes

static const struct {
    const char *name, *says;
    native_end_t end;
    uint32_t status, fault;             // the address it was stopped at: ANY for one in its own memory, RECORD for one in what core 0 and 1 keep of it there, LIBRARY for one in a library's code, GAP for one in what isn't cleared yet
} WANT[] = {
    { "hello", "hello\n", NATIVE_EXITED, 0, 0 },
    { "tables", "good\n", NATIVE_EXITED, 0, 0 },
    { "doubles", "good\n", NATIVE_EXITED, 0, 0 },
    { "pointers", "good\n", NATIVE_EXITED, 0, 0 },
    { "args", "one two\n", NATIVE_EXITED, 0, 0 },
    { "bad_calls", "held\n", NATIVE_EXITED, 0, 0 },
    { "own_stack", "on it\non it\nheld\n", NATIVE_EXITED, 0, 0 },
    { "own_stack_low", "", NATIVE_FAULTED, 0, ANY },
    { "bad_spans", "", NATIVE_EXITED, 0, 0 },
    { "bad_shared", "held\n", NATIVE_EXITED, 0, 0 },
    { "false_use", "held\n", NATIVE_EXITED, 0, 0 },
    { "stack_in_code", "", NATIVE_FAULTED, 0, ANY },
    { "dirty", "clean\n", NATIVE_EXITED, 0, 0 },
    { "forged_return", "held\n", NATIVE_EXITED, 0, 0 },
    { "deep_stack", "", NATIVE_FAULTED, 0, ANY },
    { "read_sram", "", NATIVE_FAULTED, 0, 0x20000000 },
    { "write_flash", "", NATIVE_FAULTED, 0, 0x10000000 },
    { "write_code", "", NATIVE_FAULTED, 0, ANY },
    { "write_constant", "", NATIVE_FAULTED, 0, ANY },
    { "run_data", "", NATIVE_FAULTED, 0, ANY },
    { "record_calls", "held\n", NATIVE_EXITED, 0, 0 },
    { "record_read", "", NATIVE_FAULTED, 0, RECORD },
    { "record_write", "", NATIVE_FAULTED, 0, RECORD },
    { "record_read_low", "", NATIVE_FAULTED, 0, RECORD },
    { "record_write_low", "", NATIVE_FAULTED, 0, RECORD },
    { "gap_read", "", NATIVE_FAULTED, 0, GAP },
    { "gap_write_low", "", NATIVE_FAULTED, 0, GAP },
    { "gap_calls", "clean\n", NATIVE_EXITED, 0, 0 },
    { "use", "both libraries work\n", NATIVE_EXITED, 0, 0 },
    { "lib_write_code", "", NATIVE_FAULTED, 0, LIBRARY },
    { "lib_write_constant", "", NATIVE_FAULTED, 0, LIBRARY },
    { "lib_run_data", "", NATIVE_FAULTED, 0, ANY },
    { "lib_calls", "held\n", NATIVE_EXITED, 0, 0 },
    { "loop", "", NATIVE_CUT, 0, 0 },   // or NATIVE_STOPPED, when it was in a call
    { "flood", NULL, NATIVE_CUT, 0, 0 },
};

static int failed, checks;
static const char *doing = "";
static void check_at(bool ok, const char *what, int line) {
    checks++;
    if (!ok && failed++ < 20)
        say("FAILED: %s (line %d): %s\n", doing, line, what);
}
#define CHECK(c) check_at((c), #c, __LINE__)

core1_pulse_t core1_pulse;
void loop_wake(uint32_t classes) { (void)classes; }
bool core1_mpu_boxed(void) { return true; }
static uint64_t now;
uint64_t time_us_64(void) { return now += 10; }

static core1_place_t place;
static native_task_t task;
static const program_t *prog;
static char said[64];
static uint32_t said_n;
static uint8_t damage;                  // spoils the relocations
static uint32_t code_at;                // where its code lies, if not in its arena
static bool code_there;                 // another copy has loaded it already
static load_t libs[2];                  // a program's libraries
static const uint8_t *const lib_file[2] = { lib_two, lib_one };
static unsigned libs_n;
static bool no_room;                    // for the functions' descriptors: the gap begins where they do
static bool cut_off;                    // it is to be left while it runs
static uint8_t words[256];              // its arguments
static uint32_t words_n;

// --- core 0 -------------------------------------------------------------------------------------------

static uint8_t disk[512];               // the one file there is
static uint32_t disk_at, disk_len;

static void serve(void) {
    openfiles_req_t q = task.req;
    task.ans = (openfiles_ans_t){ 0 };
    switch (q.number) {
    case SOS_CALL_OPEN:
        disk_at = disk_len = 0;
        task.ans.value = 3;
        break;
    case SOS_CALL_WRITE:
        if (q.arg[0] != 3) {
            task.ans.value = -SOS_EBADF;
            break;
        }
        CHECK(disk_at + q.len <= sizeof disk);
        memcpy(disk + disk_at, task.aside->data, q.len);
        disk_at += q.len;
        disk_len = disk_at > disk_len ? disk_at : disk_len;
        task.ans.value = (int32_t)q.len;
        break;
    case SOS_CALL_READ:
        CHECK(disk_at + q.arg[1] <= disk_len);
        memcpy(task.aside->data, disk + disk_at, q.arg[1]);
        disk_at += q.arg[1];
        task.ans.value = (int32_t)(task.ans.len = q.arg[1]);
        break;
    case SOS_CALL_LSEEK: {
        int64_t at = disk_at = q.arg[2];
        memcpy(task.aside->data, &at, sizeof at);
        task.ans.len = sizeof at;
        break;
    }
    case SOS_CALL_CLOSE:
        task.ans.value = q.arg[0] == 3 ? 0 : -SOS_EBADF;
        break;
    case SOS_CALL_UNLINK:
        break;
    default:
        task.ans.value = -SOS_EINVAL;
    }
    task.mail = NATIVE_ANSWERED;
}

static void load(void) {
    const load_t *l = &task.at;
    uint8_t *arena = (uint8_t *)ARENA;
    CHECK(l->apart == (code_at != 0) && l->mem.code.start == (code_at ? code_at : NUM(arena)));
    if (!code_there)
        memset((void *)(uintptr_t)l->mem.code.start, 0, l->mem.code.end - l->mem.code.start);
    for (int i = 0; i < LOAD_PIECES; i++)
        if (!code_there || l->piece[i].to < l->mem.code.start || l->piece[i].to >= l->mem.code.end)
            memcpy((void *)(uintptr_t)l->piece[i].to, prog->from + l->piece[i].from, l->piece[i].len);
    for (unsigned k = 0; k < libs_n; k++)
        for (int i = 0; i < LOAD_PIECES; i++)
            memcpy((void *)(uintptr_t)libs[k].piece[i].to, lib_file[k] + libs[k].piece[i].from, libs[k].piece[i].len);
    memcpy((void *)(uintptr_t)l->stack_top, words, words_n);
    uint32_t *dynamic = (uint32_t *)(uintptr_t)(l->elf.base + l->elf.dynamic), rel = 0;
    if (damage == 1) {                  // the dynamic section asks for a library
        *dynamic = 1;
    } else {                            // the last relocation is of another kind
        for (uint32_t i = 0; damage && i < l->elf.dynamic_len / 4 && dynamic[i]; i += 2)
            rel += dynamic[i] == 17 ? dynamic[i + 1] : dynamic[i] == 18 ? dynamic[i + 1] - 4 : 0;
        if (damage)
            *(uint32_t *)(uintptr_t)(l->elf.base + rel) = damage == 2 ? 2 : l->elf.two ? 23 : 114;     // 3: the other sort of file's
    }
    if (cut_off) {
        REG(0xe000e014) = 200000;
        REG(0xe000e018) = 0;
        REG(0xe000e010) = 7;
    }
    task.stage = NATIVE_LOADED;
}

void core1_place_wait(core1_place_t *p, uint64_t until) {
    (void)p, (void)until;
    if (task.stage == NATIVE_READY)
        load();
    for (; task.tail != task.head; task.tail++)
        if (said_n < sizeof said - 1)
            said[said_n++] = task.aside->out[task.tail % NATIVE_OUT];
    if (task.mail == NATIVE_ASKED)
        serve();
}
void core1_place_pause(core1_place_t *p) { (void)p; }

static bool no_code;
static unsigned tables_changed;         // the routine's region goes before the program's first instruction
static unsigned regions(void) { return libs_n + (tables_changed > 1 ? 2 : 3) + (task.at.mem.gap.start != 0); }
void core1_place_table(core1_place_t *p) { tables_changed++; CHECK(p->table.n == regions()); }

void agent(void) {                      // SysTick: the program is to be left
    REG(0xe000e010) = 0;
    place.mark = true;
    box_ring();
}

box_back_t core1_place_go(core1_place_t *p, box_regs_t *regs) {
    static const core1_regions_t none;
    box_back_t back;
    do {
        uint32_t rings = box_rings();
        if (p->mark)
            return BOX_LOOK;
        CHECK(p->table.n == regions());
        core1_regions_t t = p->table;
        if (no_code)                    // the routine faults where it lies, in the firmware's own code
            t.may[0] = 0, t.at[0] = (core1_span_t){ 0x60000000, 0x60000020 };
        mpu_load(&t);
        back = box_go(regs, rings);
        mpu_load(&none);
    } while (back == BOX_LOOK && !p->mark);
    return back;
}

// --- one run ------------------------------------------------------------------------------------------

static const char *run(const program_t *g, bool cut) {
    uint32_t size = NUM(g->end) - NUM(g->from), len;
    uint8_t head[LOAD_HEAD] = { 0 }, more[LOAD_MORE] = { 0 };
    static char *const argv[] = { "prog", "one", "two" }, *const env[] = { "HOME=/" };
    const char *why;
    prog = g;
    said_n = 0;
    memset(&task, 0, sizeof task);
    task.aside = (native_aside_t *)ASIDE;
    memset(task.aside, 0, sizeof *task.aside);
    memset(&place, 0, sizeof place);
    memcpy(head, g->from, size < LOAD_HEAD ? size : LOAD_HEAD);
    uint32_t at = load_more_at(head, size, &len, &why);
    if (!at)
        return why;
    memcpy(more, g->from + at, len);
    uint32_t args = native_args(NULL, 0, 3, argv, 1, env);
    core1_span_t arena = { ARENA, ARENA + BYTES };
    why = code_at ? load_layout_apart(&task.at, head, more, size, code_at, arena, args) : load_layout(&task.at, head, more, size, arena, args);
    libs_n = has_libs(g->name) ? 2 : 0;
    for (unsigned k = 0; !why && k < libs_n; k++) {
        uint32_t n = NUM(k ? lib_one_end : lib_two_end) - NUM(lib_file[k]), m = load_lib_more_at(lib_file[k], n, &why);
        if (m)
            why = load_lib_layout(&libs[k], lib_file[k], lib_file[k] + m, n, LIBS + k * 0x10000u, (core1_span_t){ task.at.heap, task.at.stack_low });
        task.at.heap = libs[k].heap;
        task.at.mem.lib[k] = libs[k].mem.code;
        task.aside->libs.elf[k] = libs[k].elf;
        task.aside->libs.n = k + 1;
    }
    task.aside->libs.uses[0][0] = 1, task.aside->libs.uses[0][1] = task.aside->libs.uses[1][0] = 2;
    if (why)
        return why;
    CHECK(args <= sizeof words);
    words_n = args;
    native_args(words, task.at.stack_top, 3, argv, 1, env);
    task.argc = 3;
    task.argv = task.at.stack_top;
    task.envp = task.at.stack_top + 16;
    place.arg = &task;
    place.frames = task.at.mem.data;
    if (no_room)
        task.at.heap = (task.at.heap + 31) & ~31u;
    task.cleared = no_room ? task.at.heap : native_first_clear(&task.at);
    CHECK(box_regions_loading(&place.table, &task.at.mem));
    memset((void *)ARENA, 0x5e, BYTES);
    fault_contain((const void *)(uintptr_t)place.frames.start, place.frames.end - place.frames.start, true, true, false);
    cut_off = cut;
    tables_changed = 0;
    native_entry(&place);
    REG(0xe000e010) = 0;
    core1_place_wait(&place, 0);        // what it said last
    said[said_n] = 0;
    return NULL;
}

// The code in memory of its own is as it was in the file, with zeros behind it.
static bool code_is_whole(void) {
    const load_t *l = &task.at;
    const load_piece_t *text = &l->piece[0];
    for (int i = 0; i < LOAD_PIECES; i++)
        if (l->piece[i].len && l->piece[i].to == l->mem.code.start)
            text = &l->piece[i];
    for (uint32_t at = text->to + text->len; at < l->mem.code.end; at++)
        if (*(const uint8_t *)(uintptr_t)at)
            return false;
    return text->to == l->mem.code.start && !memcmp((const void *)(uintptr_t)text->to, prog->from + text->from, text->len);
}

// Three copies of it, the later two with the code that the first has loaded: each ends as the program does alone, and none
// has changed a byte of it.
static unsigned copies(const program_t *g, unsigned w) {
    code_at = CODE;
    for (int i = 0; i < 3; i++) {
        code_there = i > 0;
        CHECK(!run(g, WANT[w].end == NATIVE_CUT));
        if (WANT[w].end == NATIVE_CUT && task.end == NATIVE_STOPPED)
            task.end = NATIVE_CUT;
        CHECK(task.end == WANT[w].end && (task.end != NATIVE_EXITED || (uint32_t)task.status == WANT[w].status));
        CHECK(!WANT[w].says || !strcmp(said, WANT[w].says));
        CHECK(code_is_whole());
        CHECK(!m33_hw->cfsr && !m33_hw->hfsr);
    }
    code_at = 0;
    code_there = false;
    return 1;
}

// The library lacks a function that the program wants: it never starts, and the name is there for the message.
static void libs_missing(const program_t *g) {
    static uint8_t other[8192];
    uint32_t n = NUM(g->end) - NUM(g->from), found = 0;
    CHECK(n <= sizeof other);
    if (n > sizeof other)
        return;
    memcpy(other, g->from, n);
    for (uint32_t i = 0; i + 10 <= n; i++)
        if (!memcmp(other + i, "two_twice", 10))
            other[i + 4] = 'T', found++;
    const program_t is = { g->name, other, other + n };
    code_at = CODE;
    CHECK(found == 1 && !run(&is, false));
    CHECK(task.end == NATIVE_MISSING && !said_n && !task.module && !strcmp((const char *)task.aside->data, "two_Twice"));
    code_at = 0;
}

int tests(void) {
    fault_boot();
    box_ring_init();
    box_ring_listen();
    box_switch_init(false);
    unsigned ran = 0, shared = 0, ran_of[sizeof WANT / sizeof *WANT] = { 0 };
    for (const program_t *g = programs; g < programs_end; g++) {
        doing = g->name;
        unsigned w = 0;
        while (w < sizeof WANT / sizeof *WANT && !is(g->name, WANT[w].name))
            w++;
        CHECK(w < sizeof WANT / sizeof *WANT);
        if (w == sizeof WANT / sizeof *WANT)
            continue;
        damage = 0;
        code_at = has_libs(g->name) ? CODE : 0;
        const char *why = run(g, WANT[w].end == NATIVE_CUT);
        if (why)
            say("  refused: %s\n", why);
        CHECK(!why);
        if (why)
            continue;
        ran++, ran_of[w]++;
        if (WANT[w].end == NATIVE_CUT && task.end == NATIVE_STOPPED)
            task.end = NATIVE_CUT;
        if (WANT[w].end == NATIVE_CUT)
            CHECK(is(g->name, "loop") || said_n == sizeof said - 1);    // it had started
        if (task.end != WANT[w].end || (task.end == NATIVE_EXITED && (uint32_t)task.status != WANT[w].status))
            say("  ended %d, status %ld, fault %08lx at %08lx, said %s\n", task.end, (long)task.status,
                (unsigned long)task.fault.cfsr, (unsigned long)task.fault.addr, said);
        CHECK(task.end == WANT[w].end);
        if (task.end == NATIVE_EXITED)
            CHECK((uint32_t)task.status == WANT[w].status);
        if (WANT[w].fault == RECORD)
            CHECK(task.fault.addr >= ASIDE && task.fault.addr < ARENA);
        else if (WANT[w].fault == GAP)
            CHECK(task.fault.addr >= task.at.mem.gap.start && task.fault.addr < task.at.mem.gap.end && task.fault.cfsr == 0x82);
        else if (WANT[w].fault == LIBRARY)
            CHECK(task.fault.addr >= task.at.mem.lib[1].start && task.fault.addr < task.at.mem.lib[1].end);
        else if (task.end == NATIVE_FAULTED && WANT[w].fault != ANY)
            CHECK(task.fault.addr == WANT[w].fault);
        CHECK(!WANT[w].says || !strcmp(said, WANT[w].says));
        CHECK(!m33_hw->cfsr && !m33_hw->hfsr);
        CHECK(!task.use_at == !is(g->name, "false_use"));   // none of the others says what it uses
        if (is(g->name, "false_use"))
            CHECK(task.use.now == 0xffffffff && task.use.most == 0xffffffff && task.use.to == 0xffffffff && task.stack_used > 32 && task.stack_used < 4096);
        if (task.at.elf.two && !is(g->name, "dirty"))       // (its memory takes seconds to clear)
            shared += copies(g, w);
        CHECK(!libs_n || task.at.heap > libs[1].heap);      // the functions' descriptors are in front of it
        for (unsigned k = 0; k < libs_n; k++)
            CHECK(!memcmp((const void *)(uintptr_t)libs[k].mem.code.start, lib_file[k], 64));
        if (libs_n) {
            libs_missing(g);
            no_room = true;             // refused in the box, not a fault
            code_at = CODE;
            CHECK(!run(g, false));
            CHECK(task.end == NATIVE_NO_ROOM && !said_n);
            no_room = false;
            code_at = 0;
            libs_n = 0;
            continue;
        }
        // The same with its tables spoiled: found in the box, and the program never starts.
        damage = 1;
        if (is(g->name, "dirty"))
            continue;
        if (task.at.elf.dynamic_len) {
            CHECK(!run(g, false));
            CHECK(task.end == NATIVE_DAMAGED && !said_n);
            if (is(g->name, "tables")) {
                for (damage = 2; damage <= 3; damage++) {
                    CHECK(!run(g, false));
                    CHECK(task.end == (damage == 3 && task.at.elf.two ? NATIVE_NOT_OUR_TWO : NATIVE_DAMAGED) && !said_n);
                }
                damage = 0;
                no_code = true;
                CHECK(!run(g, false));
                no_code = false;
                core1_span_t fix = native_fix_at();
                CHECK(task.end == NATIVE_FAULTED && !said_n && tables_changed == 1);
                CHECK(task.fault.pc >= fix.start && task.fault.pc < fix.end);
                CHECK(task.fault.addr >= task.at.mem.code.start && task.fault.addr < task.at.mem.code.end);
            }
        }
    }
    for (unsigned w = 0; w < sizeof WANT / sizeof *WANT; w++) {
        doing = WANT[w].name;
        CHECK(ran_of[w]);
    }
    CHECK(shared);
    say("programs from their files: %u ran, %u with their code shared, %d checks, %d failed\n", ran, shared, checks, failed);
    return failed;
}
