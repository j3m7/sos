// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY: the programs `core1 box` runs, and how each must end. See box_progs.c.

#ifndef SOS_BOX_PROGS_H
#define SOS_BOX_PROGS_H

#include <stdbool.h>
#include <stdint.h>

typedef enum { BOX_EXITS, BOX_FAULTS, BOX_IS_STOPPED } box_end_t;      // with status 0; itself; by us

// Why a program must fault: one of these bits of CFSR, or of the Non-secure state's. 0: any reason.
#define WHY_FETCH  (1u << 0)            // the MPU refused to run it
#define WHY_DATA   (1u << 1)            // ... a read or a write
#define WHY_FRAME  (1u << 4)            // ... the frame on the way into a handler
#define WHY_BUS    (1u << 9)            // the processor's own registers, unprivileged
#define WHY_NOCP   (1u << 19)           // a coprocessor it may not use
#define WHY_UNDEF  (1u << 16)
#define WHY_LIMIT  (1u << 20)           // the stack limit

typedef struct {
    const char *name;
    const char *entry;                  // in the section below
    box_end_t end;
    uint32_t why;                       // WHY_*, for BOX_FAULTS
    bool nonsecure;                     // `why` is the Non-secure state's
    bool interrupt;                     // core 0 interrupts core 1 while it runs
} box_prog_t;

extern const box_prog_t box_progs[];
extern const unsigned box_progs_n;
extern const char __start_box_programs[], __stop_box_programs[];       // the linker's

#endif
