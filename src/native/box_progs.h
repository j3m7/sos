// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY: the programs `core1 box` runs, and how each must end. See box_progs.c.

#ifndef SOS_BOX_PROGS_H
#define SOS_BOX_PROGS_H

#include <stdbool.h>

typedef enum { BOX_EXITS, BOX_FAULTS, BOX_IS_STOPPED } box_end_t;      // with status 0; itself; by us

typedef struct {
    const char *name;
    const char *entry;                  // in the section below
    box_end_t end;
    bool interrupt;                     // core 0 interrupts core 1 while it runs
} box_prog_t;

extern const box_prog_t box_progs[];
extern const unsigned box_progs_n;
extern const char __start_box_programs[], __stop_box_programs[];       // the linker's

#endif
