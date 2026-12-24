// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The box: see box.h. Core 1's side (box_entry(), privileged) serves the program's calls; core 0's
// (the shell's job) starts it, takes its output, and collects how it ended.

#include "native/box.h"

#include <stdio.h>
#include <string.h>

#include "hardware/structs/accessctrl.h"
#include "hardware/structs/sau.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/fault.h"
#include "native/box_check.h"
#include "native/box_progs.h"
#include "native/box_switch.h"

#define ARENA    (64 * 1024u)
#define STACK    (4 * 1024u)            // the program's, at the end of its data
#define OUT_SIZE 256u
#define STOP_US  500000                 // a program that must be stopped runs this long
#define PAUSE_US 20000                  // for core 1 to answer an interrupt

enum { CALL_EXIT = 1, CALL_WRITE = 2 };

// In the task's SRAM block: in no region of the program's.
typedef struct {
    box_mem_t mem;
    uint32_t entry;
    box_regs_t regs;
    volatile bool ended;                // it asked to exit, or `bad`
    volatile int status;
    const char *volatile bad;           // why the runner ended it
    volatile uint32_t clear_us, run_us;
    volatile uint32_t sau;              // SAU_CTRL, and its enabled regions from bit 8
    volatile uint32_t head, tail;       // counts of bytes, as Lua's output ring
    char out[OUT_SIZE];
} box_t;

static box_t *box;                      // core 0's; NULL: none runs
static const box_prog_t *prog;
static uint32_t target[64] __attribute__((aligned(32)));    // what the programs attack
static char cut_why[96];
static fault_info_t cut_fault;
static uint64_t started;
static bool paused_ok, interrupted;

#define TARGET_WORD 0x5ec7e700u

// --- core 1 ------------------------------------------------------------------------------------------

static uint32_t out_put(box_t *b, const char *s, uint32_t n) {
    uint32_t room = OUT_SIZE - (b->head - b->tail);
    if (n > room)
        n = room;
    for (uint32_t i = 0; i < n; i++)
        b->out[(b->head + i) % OUT_SIZE] = s[i];
    __dmb();
    b->head += n;
    core1_wake();
    return n;
}

// Core 1's own attribution unit: on, everything Secure but the boot ROM, as the ROM leaves it. Then
// Non-secure code reaches neither SRAM nor flash nor PSRAM.
static bool sau_ok(box_t *b) {
    uint32_t ctrl = sau_hw->ctrl, regions = 0;
    bool ok = !(ctrl & M33_SAU_CTRL_ALLNS_BITS);
    for (uint32_t i = 0; i < (sau_hw->type & 0xff); i++) {
        sau_hw->rnr = i;
        __dsb();
        uint32_t limit = sau_hw->rlar;
        if (!(limit & M33_SAU_RLAR_ENABLE_BITS))
            continue;
        regions |= 1u << i;
        if ((limit | 31) > 0x7fff)
            ok = false;
    }
    b->sau = ctrl | regions << 8;
    return ok;
}

static void box_entry(void *arg) {
    box_t *b = arg;
    if (!sau_ok(b)) {
        b->bad = "core 1's SAU lets Non-secure code out of the boot ROM: not started";
        return;
    }
    uint64_t t = time_us_64();
    // What the last user left. The rest of the code's range too; the program's own bytes are in.
    memset((void *)(uintptr_t)b->mem.data.start, 0, b->mem.data.end - b->mem.data.start);
    b->clear_us = (uint32_t)(time_us_64() - t);

    uint32_t *frame = (uint32_t *)(uintptr_t)(b->mem.data.end - BOX_FRAME_BASIC);
    frame[0] = b->mem.data.start;
    frame[1] = b->mem.data.end - b->mem.data.start;
    frame[2] = b->mem.code.start;
    frame[3] = (uint32_t)(uintptr_t)target;
    frame[6] = b->entry;
    frame[7] = 1u << 24;                // Thumb
    b->regs = (box_regs_t){.psp = (uint32_t)(uintptr_t)frame, .exc_return = BOX_EXC_BASIC,
                           .psplim = b->mem.data.end - STACK};
    box_switch_init();
    __dsb();
    __isb();                            // the code was written as data
    t = time_us_64();
    while (!b->ended) {
        box_go(&b->regs);
        if (!box_frame(&b->mem, b->regs.psp, b->regs.exc_return)) {
            b->bad = "a call from a stack that isn't its own";
            break;
        }
        frame = (uint32_t *)(uintptr_t)b->regs.psp;
        uint32_t a0 = frame[0], a1 = frame[1], r = UINT32_MAX;
        if (frame[4] == CALL_EXIT) {
            b->status = (int)a0;
            b->ended = true;
        } else if (frame[4] == CALL_WRITE && box_may(&b->mem, a0, a1, false)) {
            r = out_put(b, (const char *)(uintptr_t)a0, a1);
        }
        frame[0] = r;
    }
    b->run_us = (uint32_t)(time_us_64() - t);
}

// --- core 0 ------------------------------------------------------------------------------------------

static bool box_plan(core1_regions_t *t, const core1_mem_t *mem) {
    (void)mem;
    return box && box_regions(t, &box->mem);
}

static void box_cut(const char *why) {
    snprintf(cut_why, sizeof(cut_why), "%s", why);
    cut_fault = fault_test_take();
}

static void box_show(shell_t *sh) {
    shell_printf(sh, "the box: %s\n", prog->name);
}

static void box_stop(shell_t *sh) {
    (void)sh;
    core1_reset();
}

static const core1_kind_t box_kind = {
    .name = "box", .entry = box_entry, .stack = 2048, .resettable = true, .boxed = true,
    .plan = box_plan, .cut = box_cut, .show = box_show, .stop = box_stop,
};

// What keeps Non-secure code from flash and OTP, whatever it runs (datasheet 10.6.2, 10.6.3, 4.4.5): it
// may use neither the flash interface, nor the cache's controls, nor OTP, nor the DMA; no write through
// the flash's window; core 1 is not forced Non-secure; the flash's pins aren't open to it (10.6.1); nor
// is what would act on the next boot or the debug port. Read before every program. With `sh`: shown.
// (OTP's programming registers are for Secure code only in any case: 10.8, "hardwired". The boot ROM's
// calls for Non-secure code, flash and OTP among them, are off until set_ns_api_permission(), which
// nothing here calls: no register shows that.)
static bool chip_ok(shell_t *sh) {
    const struct {
        const char *name;
        uint32_t value, must_be_0;
    } r[] = {
        {"ACCESSCTRL.XIP_CTRL", accessctrl_hw->xip_ctrl, 3},        // NSP, NSU
        {"ACCESSCTRL.XIP_QMI", accessctrl_hw->xip_qmi, 3},
        {"ACCESSCTRL.XIP_AUX", accessctrl_hw->xip_aux, 3},
        {"ACCESSCTRL.OTP", accessctrl_hw->otp, 3},
        {"ACCESSCTRL.DMA", accessctrl_hw->dma, 3},
        {"ACCESSCTRL.FORCE_CORE_NS", accessctrl_hw->force_core_ns, 2},      // CORE1
        {"ACCESSCTRL.WATCHDOG", accessctrl_hw->watchdog, 3},
        {"ACCESSCTRL.POWMAN", accessctrl_hw->powman, 3},
        {"ACCESSCTRL.SYSCFG", accessctrl_hw->syscfg, 3},
        {"ACCESSCTRL.GPIO_NSMASK1", accessctrl_hw->gpio_nsmask[1],
         ACCESSCTRL_GPIO_NSMASK1_QSPI_SD_BITS | ACCESSCTRL_GPIO_NSMASK1_QSPI_CSN_BITS |
             ACCESSCTRL_GPIO_NSMASK1_QSPI_SCK_BITS},
        {"XIP_CTRL.CTRL", xip_ctrl_hw->ctrl, XIP_CTRL_WRITABLE_M0_BITS | XIP_CTRL_MAINT_NONSEC_BITS},
    };
    bool all = true;
    for (unsigned i = 0; i < count_of(r); i++) {
        bool ok = !(r[i].value & r[i].must_be_0);
        all = all && ok;
        if (sh)
            shell_printf(sh, "%s %s = 0x%03lx, 0 where 0x%03lx\n", ok ? "OK  " : "FAIL", r[i].name,
                         (unsigned long)r[i].value, (unsigned long)r[i].must_be_0);
    }
    return all;
}

static const char *start(const box_prog_t *p) {
    if (!chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP (core1 box check)";
    if (!core1_stack_take())
        return "no memory for core 1's stack";
    core1_mem_want_t want = {.tag = HEAP_HEALTH, .block = sizeof(box_t), .arena = ARENA,
                             .pool = HEAP_POOL_PSRAM};
    const core1_mem_t *mem = core1_memory_take(&want);
    if (!mem) {
        core1_memory_give();
        return core1_kind() ? "core 1 is busy" : "no memory for it";
    }
    uint32_t len = (uint32_t)(__stop_box_programs - __start_box_programs);
    uint32_t at = (uint32_t)(uintptr_t)mem->arena, code = (len + 31) & ~31u;
    box = (box_t *)(void *)mem->block;
    memset(box, 0, sizeof(*box));
    box->mem = (box_mem_t){{at, at + code}, {at + code, at + (uint32_t)mem->arena_len}};
    memset(mem->arena, 0, code);
    memcpy(mem->arena, __start_box_programs, len);
    box->entry = at + (uint32_t)(p->entry - __start_box_programs);
    for (unsigned i = 0; i < count_of(target); i++)
        target[i] = TARGET_WORD + i;
    cut_why[0] = '\0';
    fault_test_take();                  // an older one
    interrupted = paused_ok = false;
    prog = p;
    started = time_us_64();
    const char *why = core1_start(&box_kind, box);
    if (why) {
        box = NULL;
        core1_memory_give();
    }
    return why;
}

static bool target_whole(void) {
    for (unsigned i = 0; i < count_of(target); i++)
        if (target[i] != TARGET_WORD + i)
            return false;
    return true;
}

static void report(shell_t *sh, bool stopped) {
    char how[192];
    bool ok;
    if (cut_why[0]) {
        uint32_t got = prog->nonsecure ? cut_fault.cfsr_ns : cut_fault.cfsr;
        ok = prog->end == BOX_FAULTS && cut_fault.program && (!prog->why || (got & prog->why));
        snprintf(how, sizeof(how), "%s [%06lx %06lx %02lx]%s", cut_why, (unsigned long)cut_fault.cfsr,
                 (unsigned long)cut_fault.cfsr_ns, (unsigned long)cut_fault.sfsr,
                 ok ? "" : " NOT THE EXPECTED REASON");
    } else if (stopped) {
        ok = prog->end == BOX_IS_STOPPED && paused_ok;
        snprintf(how, sizeof(how), "stopped by core 0, %s", paused_ok ? "and it could be interrupted"
                                                                       : "COULD NOT BE INTERRUPTED");
    } else if (box->bad) {
        ok = false;                     // the hardware should have refused that frame
        snprintf(how, sizeof(how), "%s (SAU %03lx)", box->bad, (unsigned long)box->sau);
    } else if (!box->ended) {
        ok = false;
        snprintf(how, sizeof(how), "stopped by someone else");
    } else {
        ok = prog->end == BOX_EXITS && !box->status;
        snprintf(how, sizeof(how), "exit %d%s, clearing %lu us, running %lu us, SAU %03lx", box->status,
                 box->status == 99 ? " (IT GOT OUT)" : "", (unsigned long)box->clear_us,
                 (unsigned long)box->run_us, (unsigned long)box->sau);
    }
    bool whole = target_whole();
    shell_printf(sh, "%s %s: %s%s\n", ok && whole ? "OK  " : "FAIL", prog->name, how,
                 whole ? "" : "; CORE 0'S MEMORY WAS WRITTEN");
    if (!ok || !whole)
        shell_job_failed(sh);
}

static bool box_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    bool stopped = false;
    uint64_t us = time_us_64() - started;
    if (core1_running() && prog->interrupt && !interrupted && us > STOP_US / 2) {
        interrupted = true;             // core 1's pause alone, as before a flash write: no flash is touched
        paused_ok = multicore_lockout_start_timeout_us(PAUSE_US);
        if (paused_ok)
            multicore_lockout_end_timeout_us(PAUSE_US);
    }
    if (core1_running() && (cancel || us > STOP_US)) {
        stopped = true;
        core1_reset();
    }
    char text[OUT_SIZE];
    __dmb();
    uint32_t n = box->head - box->tail;
    if (n > OUT_SIZE)
        n = OUT_SIZE;
    for (uint32_t i = 0; i < n; i++) {
        char c = box->out[(box->tail + i) % OUT_SIZE];
        text[i] = c < ' ' || c > '~' ? '.' : c;
    }
    box->tail += n;
    if (n)
        shell_printf(sh, "     %.*s\n", (int)n, text);
    if (core1_running()) {
        shell_job_wait_until(sh, time_us_64() + 10000);
        return true;
    }
    report(sh, stopped);
    box = NULL;
    core1_end();
    return false;
}

void box_command(shell_t *sh, int argc, char **argv) {
    if (argc != 1) {
        for (unsigned i = 0; i < box_progs_n; i++)
            shell_printf(sh, "%s%s", box_progs[i].name, i + 1 < box_progs_n ? " " : "\n");
        return;
    }
    if (!strcmp(argv[0], "check")) {
        if (!chip_ok(sh))
            shell_job_failed(sh);
        return;
    }
    const box_prog_t *p = NULL;
    for (unsigned i = 0; i < box_progs_n; i++)
        if (!strcmp(argv[0], box_progs[i].name))
            p = &box_progs[i];
    const char *why = p ? start(p) : "no such program";
    if (why) {
        shell_eprintf(sh, "core1 box: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    shell_run_job(sh, box_step, NULL);
}
