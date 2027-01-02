// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's file, what every caller needs of it: see load.h. What its numbers say is load_elf.c's.

#include "native/load.h"

#include <string.h>

#include "native/load_elf.h"

// Files of before 2027 (native.md §12.1) may still lie on a card.
static const char *no_program(const uint8_t *head) {
    return memcmp(head, "YAFF", 4) ? "not a program file" : "the program is in an old format: build or install it again";
}

uint32_t load_more_at(const uint8_t head[LOAD_HEAD], uint64_t file, uint32_t *len, const char **why) {
    *len = ELF_NOTE;
    if (elf_is(head))
        return elf_note_at(head, file, why);
    *why = no_program(head);
    return 0;
}

uint32_t load_wish(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t unsaid,
                   uint32_t args, uint32_t most) {
    return elf_is(head) ? elf_wish(head, more, file, unsaid, args, most) : 0;
}

static const char *layout(load_t *l, const uint8_t *head, const uint8_t *more, uint64_t file, uint32_t code, core1_span_t arena,
                          uint32_t args) {
    memset(l, 0, sizeof *l);
    if (arena.start % CORE1_REGION_STEP || arena.end % CORE1_REGION_STEP)
        return "the program's memory isn't aligned";
    if (!elf_is(head))
        return no_program(head);
    l->apart = code != 0;
    return elf_layout(l, head, more, file, code, arena, args);
}

const char *load_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                        uint64_t file, core1_span_t arena, uint32_t args) {
    return layout(l, head, more, file, 0, arena, args);
}

bool load_private(const uint8_t more[LOAD_MORE]) { return elf_private(more); }
bool load_runs_lines(const uint8_t more[LOAD_MORE]) { return elf_runs_lines(more); }

uint32_t load_code(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE], uint64_t file, uint32_t *align) {
    return elf_is(head) ? elf_code(head, more, file, align) : 0;
}

const char *load_layout_apart(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_MORE],
                              uint64_t file, uint32_t code, core1_span_t arena, uint32_t args) {
    if (!code) {
        memset(l, 0, sizeof *l);
        return "the program's memory isn't aligned";
    }
    return layout(l, head, more, file, code, arena, args);
}

load_fix_t load_fixes_apart(const load_t *l, uint8_t *code, uint8_t *arena) {
    return (load_fix_t){ .image = code + (l->elf.base - l->mem.code.start), .elf = l->elf,
                         .data = arena + (l->elf.data_base + l->elf.data - l->mem.data.start) };
}

load_fix_t load_fixes(const load_t *l, uint8_t *arena) {
    return load_fixes_apart(l, arena, arena + (l->mem.data.start - l->mem.code.start));
}
