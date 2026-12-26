// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Memory protection for SOS's own code: see memguard.h.

#include "core/memguard.h"

#include <string.h>

#include "hardware/exception.h"
#include "hardware/flash.h"
#include "hardware/irq.h"
#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "pico/platform.h"

#include "core/mpu.h"

static core1_regions_t table;

extern char __flash_binary_start[], __flash_binary_end[];
extern char __ram_vectors_start[], __ram_vectors_end[];         // config/ld/section_ram_vector_table.incl
extern char __ram_code_start[], __core1_reads_data[];           // config/ld/section_default_data.incl

static uint32_t at(const char *symbol) {
    return (uint32_t)(uintptr_t)symbol;
}

void memguard_boot(void) {
    // The SDK's first flash command copies the code that turns XIP back on into the code in RAM,
    // and later ones run that copy: now, while it can be written. Any command will do: the chip's
    // ID (0x9f). Core 1 isn't running yet.
    uint8_t tx[4] = {0x9f, 0, 0, 0}, rx[4];
    uint32_t irqs = save_and_disable_interrupts();
    flash_do_cmd(tx, rx, sizeof(tx));
    restore_interrupts(irqs);

    const memguard_places_t places = {
        .image_start = at(__flash_binary_start), .image_end = at(__flash_binary_end),
        .vectors_start = at(__ram_vectors_start), .vectors_end = at(__ram_vectors_end),
        .code_start = at(__ram_code_start), .code_end = at(__core1_reads_data),
        .ram_start = SRAM_BASE, .ram_end = SRAM_END,
    };
    if (!memguard_plan(&table, &places))
        panic("memory protection: the image's places don't fit");
    memguard_load();
}

void memguard_load(void) {
    uint32_t irqs = save_and_disable_interrupts();
    mpu_load(&table);
    restore_interrupts(irqs);
}

bool memguard_holds(void) {
    return table.n && mpu_holds(&table);
}

// --- the SDK's functions that change a handler ---------------------------------------------------
// They write even a handler that is there already. In a hard assertion of theirs interrupts stay off
// and the MPU too: the board resets.

void __real_irq_set_exclusive_handler(uint num, irq_handler_t handler);
void __wrap_irq_set_exclusive_handler(uint num, irq_handler_t handler);
void __wrap_irq_set_exclusive_handler(uint num, irq_handler_t handler) {
    mpu_open_t was = mpu_open();
    __real_irq_set_exclusive_handler(num, handler);
    mpu_close(was);
}

void __real_irq_add_shared_handler(uint num, irq_handler_t handler, uint8_t order_priority);
void __wrap_irq_add_shared_handler(uint num, irq_handler_t handler, uint8_t order_priority);
void __wrap_irq_add_shared_handler(uint num, irq_handler_t handler, uint8_t order_priority) {
    mpu_open_t was = mpu_open();
    __real_irq_add_shared_handler(num, handler, order_priority);
    mpu_close(was);
}

void __real_irq_remove_handler(uint num, irq_handler_t handler);
void __wrap_irq_remove_handler(uint num, irq_handler_t handler);
void __wrap_irq_remove_handler(uint num, irq_handler_t handler) {
    mpu_open_t was = mpu_open();
    __real_irq_remove_handler(num, handler);
    mpu_close(was);
}

exception_handler_t __real_exception_set_exclusive_handler(enum exception_number num,
                                                           exception_handler_t handler);
exception_handler_t __wrap_exception_set_exclusive_handler(enum exception_number num,
                                                           exception_handler_t handler);
exception_handler_t __wrap_exception_set_exclusive_handler(enum exception_number num,
                                                           exception_handler_t handler) {
    mpu_open_t was = mpu_open();
    exception_handler_t before = __real_exception_set_exclusive_handler(num, handler);
    mpu_close(was);
    return before;
}

// --- testing -------------------------------------------------------------------------------------

#ifdef SOS_TEST_COMMANDS
#include "core/heaptag.h"
#if SOS_BOARD_PLUS2
#include "core/psheap.h"
#endif

#define BX_LR 0x4770u                   // return: all the code the tests run

static void run_at(volatile uint16_t *where) {
    where[0] = BX_LR;
    where[1] = BX_LR;
    __dsb();
    __isb();
    ((void (*)(void))((uintptr_t)where | 1u))();
}

static void write_back(uint32_t address) {      // the word that is there: harmless if let through
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)address;
    *p = *p;
    __dsb();
}

const char *const memguard_tests[] = {"run-heap", "run-stack", "run-static", "run-psram",
                                      "write-vectors", "write-code", "write-image", NULL};

bool memguard_test(const char *what) {
    static volatile uint16_t in_bss[2];
    volatile uint16_t on_stack[2];
    if (!strcmp(what, "run-heap")) {
        void *p = heap_alloc(HEAP_HEALTH, 16);
        if (!p)
            return false;
        run_at(p);
        heap_release(HEAP_HEALTH, p);
    } else if (!strcmp(what, "run-stack")) {
        run_at(on_stack);
    } else if (!strcmp(what, "run-static")) {
        run_at(in_bss);
#if SOS_BOARD_PLUS2
    } else if (!strcmp(what, "run-psram")) {
        void *p = psheap_ready() ? psheap_alloc(16) : NULL;
        if (!p)
            return false;
        run_at(p);
        psheap_free(p);
#endif
    } else if (!strcmp(what, "write-vectors")) {
        write_back(at(__ram_vectors_start) + 8);
    } else if (!strcmp(what, "write-code")) {
        write_back(at(__core1_reads_data) - 4);
    } else if (!strcmp(what, "write-image")) {
        write_back(at(__flash_binary_start) + 256);
    } else {
        return false;
    }
    return true;
}

static volatile unsigned ran;
static void first(void) { ran += 1; }
static void second(void) { ran += 16; }

static unsigned runs(void) {
    ran = 0;
    irq_set_pending(SPARE_IRQ_0);
    __dsb();
    __isb();
    return ran;
}

bool memguard_test_handlers(void) {
    irq_add_shared_handler(SPARE_IRQ_0, first, 1);
    irq_set_enabled(SPARE_IRQ_0, true);
    unsigned one = runs();
    irq_add_shared_handler(SPARE_IRQ_0, second, 2);
    unsigned both = runs();
    irq_remove_handler(SPARE_IRQ_0, first);
    unsigned other = runs();
    irq_set_enabled(SPARE_IRQ_0, false);
    irq_remove_handler(SPARE_IRQ_0, second);
    return one == 1 && both == 17 && other == 16;
}

void memguard_test_off(void) {
    mpu_open_t was = mpu_open();
    was.ctrl = 0;
    mpu_close(was);
}
#endif
