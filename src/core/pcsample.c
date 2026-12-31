// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The sampler: see pcsample.h.

#include "core/pcsample.h"

#include <stdlib.h>
#include <string.h>

#include "hardware/irq.h"
#include "hardware/regs/addressmap.h"
#include "hardware/structs/sio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico.h"

#include "core/heap.h"
#include "core/heaptag.h"

#define CORES     2
#define COUNT     4000
#define COUNT_MAX 20000
#define US_MIN    20
#define US_MAX    100000
#define FRAME_PC  6                     // the interrupted address, in words from the frame's start

// Each core writes its own row's count and its own buffer; core 0 sets the rest while `on` is false.
static uint32_t *pcs[CORES];
static volatile unsigned count[CORES];
static volatile bool on;
static unsigned cap, period_us;
static uint32_t rnd[CORES] = {12345, 54321};
static unsigned dump_at;

static void __not_in_flash_func(arm)(unsigned core) {
    rnd[core] = rnd[core] * 1103515245u + 12345u;
    uint32_t wait = period_us - period_us / 4 + (rnd[core] >> 16) % (period_us / 2 + 1);
    timer1_hw->alarm[core] = timer1_hw->timerawl + wait;
}

// The stack pointer is a program's own, so it is looked at before it is read, though the hardware has
// just written the frame there with the program's rights.
static bool __not_in_flash_func(readable)(uint32_t frame) {
    return frame % 4 == 0 && ((frame >= SRAM_BASE && frame <= SRAM_END - 32) ||
                              (frame >= XIP_BASE && frame <= XIP_END - 32));    // the PSRAM's window too
}

static void __attribute__((used)) __not_in_flash_func(take)(uint32_t frame) {
    unsigned core = sio_hw->cpuid;
    timer1_hw->intr = 1u << core;
    if (!on || count[core] >= cap)
        return;
    pcs[core][count[core]] = readable(frame) ? ((const uint32_t *)(uintptr_t)frame)[FRAME_PC] : 0;
    count[core]++;
    arm(core);
}

static void __attribute__((naked, no_instrument_function)) __not_in_flash_func(entry)(void) {
    __asm volatile(
        "tst lr, #4\n"                  // EXC_RETURN: which stack has the frame
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "ldr r1, =take\n"
        "bx r1\n"
        ".ltorg\n");
}

// From outside the handler: an interrupt between reading the time and writing the alarm could leave
// the alarm in the past, 71 minutes away.
static void arm_first(unsigned core) {
    uint32_t irqs = save_and_disable_interrupts();
    arm(core);
    restore_interrupts(irqs);
}

static void listen(unsigned core) {
    irq_set_priority(TIMER1_IRQ_0 + core, PICO_HIGHEST_IRQ_PRIORITY);
    irq_set_enabled(TIMER1_IRQ_0 + core, true);     // in this core's own interrupt controller
}

void pcsample_core1(void) {
    listen(1);
    if (on)                             // a reset of the core may have come between two alarms
        arm_first(1);
}

static void stop(void) {
    on = false;
    timer1_hw->armed = (1u << CORES) - 1;           // write 1 to disarm
    busy_wait_us(10);                   // a handler that saw `on` is over
    timer1_hw->armed = (1u << CORES) - 1;           // what it armed
}

static void release(void) {
    stop();
    for (unsigned c = 0; c < CORES; c++) {
        heap_release(HEAP_SHELL, pcs[c]);
        pcs[c] = NULL;
        count[c] = 0;
    }
}

static const char *start(unsigned us, unsigned n) {
    static bool ready;
    release();
    for (unsigned c = 0; c < CORES; c++) {
        pcs[c] = heap_alloc_reserved(HEAP_SHELL, n * sizeof(uint32_t));
        if (!pcs[c]) {
            release();
            return "not enough memory";
        }
    }
    if (!ready) {
        ready = true;
        for (unsigned c = 0; c < CORES; c++)
            irq_set_exclusive_handler(TIMER1_IRQ_0 + c, entry);
        listen(0);
        hw_set_bits(&timer1_hw->inte, (1u << CORES) - 1);
    }
    cap = n;
    period_us = us;
    __dmb();
    on = true;
    for (unsigned c = 0; c < CORES; c++)
        arm_first(c);
    return NULL;
}

static bool dump_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    while (dump_at < count[0] + count[1]) {
        if (!shell_job_room(sh, 160))
            return true;
        unsigned core = dump_at >= count[0];
        unsigned i = core ? dump_at - count[0] : dump_at;
        shell_printf(sh, "%c", 'A' + (int)core);
        for (unsigned k = 0; k < 12 && i < count[core]; k++, i++, dump_at++)
            shell_printf(sh, " %lx", (unsigned long)pcs[core][i]);
        shell_printf(sh, "\n");
    }
    return false;
}

void sample_command(shell_t *sh, char *args) {
    char *end;
    if (!args || !*args) {
        shell_printf(sh, "%s: core 0: %u, core 1: %u samples of %u\n", on ? "sampling" : "stopped",
                     count[0], count[1], cap);
    } else if (!strcmp(args, "off")) {
        release();
    } else if (!strcmp(args, "dump")) {
        stop();
        dump_at = 0;
        shell_run_job(sh, dump_step, NULL);
    } else {
        unsigned long us = strtoul(args, &end, 10), n = *end == ' ' ? strtoul(end + 1, &end, 10) : COUNT;
        if (*end || us < US_MIN || us > US_MAX || !n || n > COUNT_MAX) {
            shell_eprintf(sh, "usage: sample [<us> [<count>] | dump | off] (%u to %u us, %u samples at "
                         "most)\n", US_MIN, US_MAX, COUNT_MAX);
            shell_job_misused(sh);
            return;
        }
        const char *why = start((unsigned)us, (unsigned)n);
        if (why) {
            shell_eprintf(sh, "sample: %s\n", why);
            shell_job_failed(sh);
        }
    }
}
