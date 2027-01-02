// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// load.h's functions for a file that starts with ELF's magic bytes (docs/design/program-file.md §3 to §5).

#ifndef SOS_NATIVE_LOAD_ELF_H
#define SOS_NATIVE_LOAD_ELF_H

#include "native/abi.h"
#include "native/load.h"

#define ELF_SEGMENTS 12u                // program headers, right behind the header: LLVM's linker makes ten
#define ELF_NOTE     28u                // our note's bytes
#define ELF_CALLS    SOS_ABI_VERSION    // the version of the calls it names

bool elf_is(const uint8_t *head);
bool elf_private(const uint8_t *more);
bool elf_runs_lines(const uint8_t *more);
uint32_t elf_note_at(const uint8_t *head, uint64_t file, const char **why);
uint32_t elf_wish(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t unsaid, uint32_t args, uint32_t most);
uint32_t elf_code(const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t *align);
// `code`: where a file in two parts has its code, outside of the arena; 0: at the arena's start.
const char *elf_layout(load_t *l, const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t code, core1_span_t arena,
                       uint32_t args);

#endif
