// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's run (docs/design/native.md §12.2, §12.4): what core 1's side (run_core1.c, privileged,
// it serves the program's calls) and core 0's (run_host.c, it loads the file and takes the output) share,
// and the pure part of core 1's (run_call.c), tested on the host.

#ifndef SOS_NATIVE_RUN_H
#define SOS_NATIVE_RUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_places.h"
#include "core/fault_rule.h"
#include "files/openfiles.h"
#include "native/abi.h"
#include "native/box_check.h"
#include "native/load.h"
#include "native/load_lib.h"
#include "net/progconn_abi.h"

#define NATIVE_OUT      2048u           // the output's ring
#define NATIVE_ARGS_MAX 4096u           // bytes of arguments and environment, their pointers included
#define NATIVE_WORDS    256             // arguments at most: a line's, its patterns expanded
#define NATIVE_LINE     257u            // a line typed, with its newline
#define NATIVE_NAME     48u             // a function's name in a message, cut to fit
#define NATIVE_LAST     256u            // bytes kept of what isn't shown while its screen is open

// --- run_call.c ------------------------------------------------------------------------------------

typedef enum {
    NATIVE_ANSWER,                      // `value` is the call's answer
    NATIVE_EXIT,                        // over, with status `value`
    NATIVE_PRINT,                       // `len` bytes at `at`, checked, to the terminal; that's the answer
    NATIVE_ASK,                         // core 0's: `req`, with its data from `in`, the answer's to `out`
    NATIVE_TTY,                         // whether file `value` is a terminal
    NATIVE_CLOCK,                       // the time since the start, to `at`, checked
    NATIVE_SLEEP,                       // `us`
    NATIVE_HEAP,                        // where its free memory is, to `at`, checked. `value`: it will ask for what isn't cleared yet
    NATIVE_HEAP_TO,                     // ... and does, up to `at`, which is checked where it is done
    NATIVE_SAYS_CUT,                    // its output isn't whole; `value` is the answer
} native_do_t;

typedef struct {
    uint32_t at, len;
} native_part_t;

typedef struct {
    native_do_t what;
    int32_t value;
    uint32_t at, len;
    uint64_t us;
    openfiles_req_t req;                // req.len is that of the two parts of `in` together
    native_part_t in[2];                // one after the other
    native_part_t out;                  // the most the answer's data may be
    uint32_t use;                       // NATIVE_HEAP: where the program keeps its sos_use_t, checked; 0: it has none
} native_look_t;

// What the call `number` with the words `a` asks for. Every span is checked before anyone touches it, and
// no address goes into `req`.
native_look_t native_look(const box_mem_t *mem, uint32_t number, const uint32_t a[4]);

// argv, envp and their strings as they lie at address `at` (8-byte aligned): the bytes that takes, a
// multiple of 8, or 0 for more than NATIVE_ARGS_MAX or NATIVE_WORDS. With `out` NULL it only counts.
// argv is at `at`, envp after argv's NULL.
uint32_t native_args(uint8_t *out, uint32_t at, int argc, char *const *argv, int envc, char *const *env);

// What is cleared of a program's memory before it starts: its data and as much behind them as most small programs need, the
// addresses of functions that link_fix() lists there included. The rest when its library asks. Where that ends: a multiple of
// 32, or the end of its memory when no more than that would be left. native_gap() is what then lies between it and the stack.
#define NATIVE_CLEAR_MORE (64u * 1024)
uint32_t native_first_clear(const load_t *l);
core1_span_t native_gap(const load_t *l, uint32_t cleared);

// --- what it uses of its memory (run_call.c) ---------------------------------------------------------

// The program's sos_use_t at `at`, copied by the core that runs it: no other one ever reads at an address of a program's choice. The
// address is checked again, and each word read once, as the program may share it with who knows what. False: nothing was copied.
bool native_use_copy(const box_mem_t *mem, uint32_t at, volatile sos_use_t *to);

// How much of its stack has been used, by the lowest word that isn't 0 any more: it was all 0 at the start. `sp`: the lowest stack
// pointer seen at a call (0: none), which has to do for a stack larger than NATIVE_STACK_LOOK. That one is read in about 2.5 ms.
#define NATIVE_STACK_LOOK (64u * 1024)
uint32_t native_stack_used(const load_t *l, uint32_t sp);

typedef struct {
    uint32_t given;                     // what it has for itself: what progmem shows isn't in it
    bool known;                         // the rest is: it said what it uses
    uint32_t now, most;                 // of `given`; `most` goes by how far the heap went, which is what it needs to have
    uint32_t heap, blocks, stack;       // how far the heap went, the most in use in it at once (0: not known), the stack at its deepest
} native_used_t;
// `code`: bytes of code beside the arena that are its own; `stack`: native_stack_used(). Whatever is in `use`, nothing is above `given`.
native_used_t native_used(const load_t *l, uint32_t code, const sos_use_t *use, uint32_t stack);

// The arena in which a program would have got what it was refused, in bytes: `wish` is its address, which may be any number.
// 0: it is none behind its heap. NATIVE_TOO_MUCH: no program can have that.
#define NATIVE_TOO_MUCH UINT32_MAX
uint32_t native_arena(const load_t *l);
uint32_t native_needed(const load_t *l, uint32_t wish);

// --- the two sides ---------------------------------------------------------------------------------

typedef enum { NATIVE_CLEARING, NATIVE_READY, NATIVE_LOADED } native_stage_t;
typedef enum { NATIVE_NO_MAIL, NATIVE_ASKED, NATIVE_ANSWERED } native_mail_t;

// Of a file on the card, which native_poll() serves by itself: no shell, no screen and no connection has a part in it.
static inline bool native_file_call(const openfiles_req_t *req) {
    if (req->number >= SOS_CALL_EXIT || (req->number == SOS_CALL_READ && req->arg[0] == 0))
        return false;
    return (req->number != SOS_CALL_READ && req->number != SOS_CALL_WRITE && req->number != SOS_CALL_CLOSE) ||
           req->arg[0] - SOS_CONN_FIRST >= SOS_CONN_MAX;
}
typedef enum {
    NATIVE_RUNS, NATIVE_EXITED, NATIVE_STOPPED, NATIVE_DAMAGED, NATIVE_NOT_OUR_TWO, NATIVE_BAD_STACK, NATIVE_BAD_CHIP,
    NATIVE_FAULTED, NATIVE_CUT, NATIVE_MISSING, NATIVE_NO_ROOM,
} native_end_t;

// The large parts of a program's record, in PSRAM (docs/design/psram.md §3.3): bytes that come from the program or go to it, and
// so lie in its own memory there as well. In no region of any program's, and wiped at its end (core/core1_mem.h). What decides
// anything is in native_task_t, in SRAM: lengths, places, the request, its answer, registers.
typedef struct {
    uint8_t data[SOS_IO_MAX];           // a call's; before the start a piece of the program on its way
    char out[NATIVE_OUT];               // the output's ring
    char line[NATIVE_LINE];             // core 0's alone: what the person typed, until it is read
    char last[NATIVE_LAST];             // ... and the end of what it printed under its screen
    openfiles_paths_t paths;            // core 0's alone
    openfiles_mark_path_t marks[OPENFILES_MARKS];   // ... and its unfinished files'
    // For link_fix(), which has no more rights than the program: so nothing that SOS goes by is in it. Read before the program runs.
    load_libs_t libs;
} native_aside_t;

// In the task's SRAM block: in no region of the program's. Core 0 fills it before the start.
typedef struct {
    native_aside_t *aside;
    load_t at;
    uint32_t cleared;                   // what core 1 clears before the start, up to here and the stack: native_first_clear()
    uint32_t argc, argv, envp;
    bool tty[3];                        // file 0, 1, 2: a person is at the other end
    // Core 1 clears the data region and says READY; core 0 clears the code region, which core 1 can't
    // write, reads the file into both and says LOADED.
    volatile native_stage_t stage;
    // Core 1's from here.
    volatile native_end_t end;
    volatile int32_t status;
    volatile bool output_cut;           // it said so (SOS_CALL_OUTPUT_CUT)
    uint32_t module;                    // NATIVE_DAMAGED, NATIVE_MISSING: of which module; 0: the program. The name is in aside->data then
    fault_info_t fault;                 // NATIVE_FAULTED: what is known of it
    box_regs_t regs;
    // What it uses (native_use_copy()): `use` is as of its last call, and of its end.
    uint32_t use_at;                    // where the program has it; 0: nowhere
    volatile sos_use_t use;
    volatile uint32_t low_sp;           // the lowest stack pointer at a call, in its stack; 0: no call yet
    volatile uint32_t stack_used;       // at its end; 0: not known
    volatile uint32_t refused;          // the highest address it asked for behind its heap (SOS_CALL_HEAP_TO); 0: it never did
    uint32_t doubles[CORE1_DOUBLES_WORDS];  // the double coprocessor's state while another one's is in it
    volatile uint32_t head;             // bytes ever put into aside->out
    volatile bool err;                  // what is in it went to file 2; changes only while it is empty
    volatile uint32_t tail;             // ... and taken: core 0's
    // A call for core 0. Core 1 fills `req` and aside->data and says ASKED, last; then they are core 0's until it
    // has filled `ans` and aside->data and says ANSWERED.
    volatile native_mail_t mail;
    openfiles_req_t req;
    openfiles_ans_t ans;
} native_task_t;

void native_entry(core1_place_t *p);    // core 1, in the program's place; `arg` is its native_task_t

// Where load_fix() lies in the firmware, for the table of a start: whole regions' lines with nothing else in them.
core1_span_t native_fix_at(void);

#endif
