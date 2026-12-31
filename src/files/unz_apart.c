// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See unz_apart.h. The exchange itself, and what core 0 checks of it, is unz_pair.c. This starts the service, tells it that
// there is a word, and sees that it is over: by a fault, because it computes without end, or because core 1 was reset.

#include "files/unz_apart.h"

#ifdef CORE1_USER

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/runid.h"
#include "files/unz_pair.h"
#include "files/unz_wrong.h"
#include "shell/shell.h"

#define SERVICE_STACK 1536u

typedef unz_block_t block_t;

// Core 0's part, in the memory the service can't reach, as the runner's record of it.
struct unz_apart {
    core1_user_t user;                  // first: the place's `arg`
    core1_place_t *place;
    unz_ask_t ask;
    uint32_t answers;                   // when `used` was read
    uint64_t used;                      // of core 1, at the last answer
    bool told_why;                      // its fault is logged
    bool cut;                           // core 1 was reset
    // For `ps`.
    uint16_t uid;
    char user_name[SHELL_USER_MAX + 1], cmd[16];
    const struct shell *shell;          // NULL: nobody's any more
    const void *line;
};

// --- the service: without privilege, on core 1 ----------------------------------------------------------

static void service(void *arg) {
    block_t *b = arg;
    if (!unz_task_begin(&b->says, b->window, false))
        return;
    for (;;) {
        uint32_t word;
        if (unz_task_step(&b->says, b->told, &word) == UNZ_STEP_ANSWERED)
            core1_user_wake();
        else
            core1_user_room(word);
    }
}

// --- core 0 ---------------------------------------------------------------------------------------------

static const volatile uint32_t *words(const core1_mem_t *mem) {
    return &((const unz_told_t *)(const void *)mem->told)->word;
}

static void row(void *of, core1_row_t *r) {
    const struct unz_apart *a = of;
    const core1_mem_t *m = core1_place_memory(a->place);
    r->uid = a->uid;
    r->user = a->user_name;
    r->shell = a->shell;
    r->line = a->line;
    r->mem_bytes = (uint32_t)(m->priv_len + m->told_len + m->stack_len + m->block_len + m->arena_len);
    snprintf(r->what, sizeof r->what, "unpacking (%s)", a->cmd);
    core1_row_name(r, 0, strlen(r->what));                      // the command's name, and no file's
}

static void was_cut(void *of, const char *why) {
    (void)why;
    ((struct unz_apart *)of)->cut = true;
}

static void watch(void *of);

static const core1_place_kind_t kind = {
    .name = "unpacking", .entry = core1_user_entry, .patience_s = 1, .leaves = true, .row = row, .cut = was_cut, .watch = watch,
};

static const core1_mem_want_t want = {
    .tag = HEAP_ZLIB, .priv = sizeof(struct unz_apart), .told = sizeof(unz_told_t), .stack = SERVICE_STACK,
    .block = sizeof(block_t), .arena = GZ_WINDOW, .pool = HEAP_POOL_PSRAM,
};

size_t unz_heap_apart(void) {
    return core1_place_bring_sram(&want);
}

static void look(unz_t *u) {
    const unz_ask_t *a = &u->apart->ask;
    u->ended = a->ended;
    u->trailing_zeros = a->trailing_zeros;
    u->in_total = a->in_total;
    u->used = a->used;
    u->out_total = a->out_total;
    u->error = a->error;
}

static bool refused(unz_t *u, const char *why) {
    u->error = why;
    return false;
}

bool unz_init_apart(unz_t *u, const struct shell *sh, const char *cmd) {
    *u = (unz_t){0};
    if (!box_chip_ok(NULL))
        return refused(u, "the chip's settings would let Non-secure code reach flash or OTP");
    const char *no = core1_place_bring_refusal();
    if (no)
        return refused(u, no);
    core1_place_t *p = core1_place_bring(&want);
    if (!p) {                           // without PSRAM, or with none left, the window is in SRAM
        core1_mem_want_t near = want;
        near.pool = HEAP_POOL_SRAM;
        p = core1_place_bring(&near);
    }
    if (!p)
        return refused(u, "out of memory");
    const core1_mem_t *mem = core1_place_memory(p);
    unz_told_t *told = (unz_told_t *)(void *)mem->told;
    block_t *b = (block_t *)(void *)mem->block;
    b->told = told;
    b->window = mem->arena;
    struct unz_apart *a = core1_place_priv(p);
    a->user = (core1_user_t){.entry = service, .arg = b, .mem = mem, .taken = words, .serves = true};
#ifdef SOS_BOX_TEST
    if (unz_wrong)
        a->user.entry = unz_wrong->fn;
#endif
    a->place = p;
    a->uid = shell_uid(sh);
    a->shell = sh;
    a->line = shell_job_owner((shell_t *)(uintptr_t)sh);
    snprintf(a->user_name, sizeof a->user_name, "%s", shell_user(sh) ? shell_user(sh) : "");
    snprintf(a->cmd, sizeof a->cmd, "%s", cmd);
    unz_ask_begin(&a->ask, told, &b->says, false);
    p->arg = &a->user;
    uint32_t low = (uint32_t)(uintptr_t)mem->stack;
    p->frames = (core1_span_t){low, low + (uint32_t)mem->stack_len};
    const char *why = !core1_user_table(&p->table, mem, CORE1_VARS_NONE) ? "its memory can't be protected (a bug)"
                      : core1_place_start(p, &(core1_place_job_t){.kind = &kind, .name = "unpacking", .id = runid_next(), .of = a});
    if (why) {
        core1_place_give(p);
        return refused(u, why);
    }
    u->apart = a;
    return true;
}

// It is over, though its command isn't: the log has the address, and `health` counts a fault as the firmware's.
static void say_why(struct unz_apart *a) {
    char why[160];
    if (a->told_why || core1_place_running(a->place))
        return;
    a->told_why = true;
    if (a->user.end == CORE1_USER_FAULTED)
        core1_place_fault_text(a->place, &a->user.fault, why, sizeof why);
    else if (a->user.end == CORE1_USER_BAD_STACK || a->user.end == CORE1_USER_BAD_CALL ||
             a->user.end == CORE1_USER_LEFT || a->user.end == CORE1_USER_BAD_CHIP)
        core1_place_bad_text(a->place, core1_user_end_text((core1_user_end_t)a->user.end), why, sizeof why);
}

static void stopped(struct unz_apart *a) {
    say_why(a);
    unz_ask_lost(&a->ask, a->cut ? UNZ_CUT : a->place->stop ? UNZ_KILLED : UNZ_STOPPED);        // (no fault of the data's)
    core1_place_stop(a->place);         // it may still compute
}

// Whether it has had too much of core 1 since its last answer. A core 1 that others keep busy doesn't count against it.
static bool too_long(struct unz_apart *a, uint32_t answers) {
    uint64_t used = core1_place_used(a->place);
    if (answers != a->answers) {
        a->answers = answers;
        a->used = used;
    }
    return used - a->used > UNZ_PIECE_US;
}

// The same while its command isn't asking, since nobody takes its output or its input is long in coming.
static void watch(void *of) {
    struct unz_apart *a = of;
    uint32_t answers = a->user.stats.wakes;
    // More answers than it has buffers: it only says that it gets on, and too_long() goes by that.
    if (!a->ask.lost && (answers - a->ask.read > 2 || too_long(a, answers)))
        stopped(a);
}

unz_result_t unz_apart_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap, size_t *out_len) {
    struct unz_apart *a = u->apart;
    // In this order: one that waits, or is over, has given all its answers before.
    bool runs = core1_place_running(a->place);
    bool waits = a->place->waiting == CORE1_WAIT_OUTPUT;
    __dmb();
    waits = waits && a->user.room_after == a->ask.told->word;
    __dmb();
    uint32_t answers = a->user.stats.wakes;
    __dmb();
    bool before = a->ask.lost, ring;
    unz_ask_result_t r = unz_ask_feed(&a->ask, answers, waits, in, in_len, out, out_cap, out_len, &ring);
    if (ring)
        core1_place_news(a->place);
    if (r == UNZ_ASK_WAIT && (!runs || too_long(a, answers))) {
        stopped(a);
        r = UNZ_ASK_FAILED;
    } else if (a->ask.lost && !before) {
        stopped(a);
    }
    look(u);
    return r == UNZ_ASK_OK ? UNZ_OK : r == UNZ_ASK_WAIT ? UNZ_WAIT : UNZ_FAILED;
}

bool unz_apart_pending(const unz_t *u) {
    return unz_ask_pending(&u->apart->ask);
}

bool unz_apart_finish(unz_t *u) {
    bool ok = unz_ask_finish(&u->apart->ask);
    look(u);
    return ok;
}

void unz_apart_end(unz_t *u) {
    struct unz_apart *a = u->apart;
    u->apart = NULL;
    say_why(a);
    a->shell = NULL;                    // it may be gone before the memory is
    a->line = NULL;
    core1_place_end(a->place);
}

#endif
