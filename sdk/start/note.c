// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What an ELF program says about itself (docs/design/program-file.md §3). Only built from source, with each program: the heap it
// wants, in bytes, is -DSOS_HEAP=<bytes>; our own compiler's linker writes it over this one with -heap-size.

#include "native/abi.h"

#ifndef SOS_HEAP
#define SOS_HEAP 0                      // no wish
#endif

__attribute__((section(".note.sos"), used, aligned(4)))
static const struct {
    unsigned name_len, len, type;
    char name[4];
    unsigned calls, heap, finds;
} note = { 4, 12, 1, "SOS", SOS_ABI_VERSION, SOS_HEAP, 0 };      // its data is found relative to PC
