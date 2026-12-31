// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/load.c and load_fix.c: a native program's file laid out in an arena and its addresses put
// in (docs/design/native.md §12.1), with files the pinned compiler made (tests/data/native), and with
// each part of one spoiled.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "native/load.h"

#include "test.h"

#ifndef NATIVE_DATA
#error "NATIVE_DATA: the directory of the program files"
#endif

#define BASE    0x11200000u             // the arena, as a program would see it
#define ROUTINE 300u
#define ARGS    512u

// The header's fields, by where they are.
enum {
    TYPE = 4, ARCH = 5, VERSION = 7, CODE = 8, INIT = 12, DATA = 16, BSS = 20, ENTRY = 24, LIBRARIES = 28,
    ALIGN = 30, SEPARATE = 31, SYMBOL_RELOCS = 36, LOCAL_RELOCS = 40, DATA_RELOCS = 44, COPY_RELOCS = 48,
    EXPORTS = 52, IMPORTS = 56, GOT = 60, GOT_PLT = 64, PLT = 68, ARCH_AT = 72, RELOCS_AT = 80, TEXT_AT = 92,
    STACK = 112, HEAP = 116, CONSTANTS = 120, DATA_ALIGN = 124, DATA_PHASE = 128, DEBUG_AT = 136,
};

static uint8_t file[16384];
static size_t file_len;
static _Alignas(4096) uint8_t arena[256 * 1024];
static load_t l;

static void read_file(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", NATIVE_DATA, name);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    file_len = f ? fread(file, 1, sizeof file, f) : 0;
    if (f)
        fclose(f);
    CHECK(file_len > LOAD_HEAD_YAFF && file_len < sizeof file);
}

static bool says(const char *why, const char *want) {
    return want ? why && !strcmp(why, want) : !why;
}

#define DATA_AT (l.piece[LOAD_DATA].to)

static uint32_t get(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint32_t at(uint32_t address) {  // a word of the program's
    CHECK(address >= BASE && address <= BASE + sizeof arena - 4);
    return address >= BASE && address <= BASE + sizeof arena - 4 ? get(arena + (address - BASE)) : 0;
}

static const char *lay_in(uint32_t bytes) {
    const char *why;
    uint32_t len, arch_at = load_more_at(file, file_len, &len, &why);
    if (!arch_at)
        return why;
    return load_layout(&l, file, file + arch_at, file_len, (core1_span_t){ BASE, BASE + bytes }, ROUTINE, ARGS);
}

static const char *lay(void) {
    return lay_in(sizeof arena);
}

// As the runner will: all zero, the pieces copied, the routine.
static int load(void) {
    memset(arena, 0, sizeof arena);
    for (int i = 0; i < LOAD_PIECES; i++) {
        CHECK((uint64_t)l.piece[i].from + l.piece[i].len <= file_len);
        CHECK(l.piece[i].to >= BASE && l.piece[i].to - BASE + (uint64_t)l.piece[i].len <= sizeof arena);
        memcpy(arena + (l.piece[i].to - BASE), file + l.piece[i].from, l.piece[i].len);
    }
    load_fix_t f = load_fixes(&l, arena);
    return load_fix(&f);
}

static bool in(core1_span_t s, uint32_t a) {
    return a >= s.start && a < s.end;
}

TEST(hello) {
    read_file("hello-O2");
    CHECK(!lay());
    CHECK_EQ(l.mem.code.start, BASE);
    CHECK_EQ(l.mem.code.end, l.mem.data.start);
    CHECK_EQ(l.mem.data.end, BASE + sizeof arena);
    CHECK_EQ(l.mem.code.end % 32, 0);
    CHECK(in(l.mem.code, l.entry) && (l.entry & 1));
    CHECK(in(l.mem.code, l.routine_at) && l.routine_at % 8 == 0 && l.mem.code.end - l.routine_at >= ROUTINE);
    CHECK_EQ(l.stack_top, BASE + sizeof arena - ARGS);
    CHECK_EQ(l.stack_top - l.stack_low, LOAD_STACK);
    CHECK(l.heap <= l.stack_low);
    CHECK_EQ(load(), 0);
    CHECK_EQ(at(l.table_at + 3 * 8), DATA_AT);          // entry 3: the constants
    CHECK(!memcmp(arena + (DATA_AT - BASE), "hello\n", 7));
    CHECK_EQ(get(arena + (l.heap - BASE)), 0);          // the tables are gone
}

TEST(a_large_bss) {
    read_file("args-O0");
    CHECK(!lay());
    CHECK_EQ(load(), 0);
    CHECK(l.table_at - DATA_AT >= 70000);
    for (uint32_t a = DATA_AT + l.piece[LOAD_DATA].len; a < l.table_at; a += 4)
        if (at(a))
            CHECK(!"not zero");
}

// Every fix-up of a file against the address the linker wrote, moved to where its section is now.
static void compare(const char *name, unsigned want_labels) {
    read_file(name);
    CHECK(!lay());
    CHECK_EQ(load(), 0);
    uint32_t text = l.piece[LOAD_TEXT].len, linked = text, rel = l.piece[LOAD_RELOCS].from;
    uint32_t align = get(file + DATA_ALIGN), phase = get(file + DATA_PHASE);
    CHECK_EQ(DATA_AT % align, phase);
    while (linked % align != phase)
        linked++;
    CHECK_EQ(l.locals, 11);
    CHECK_EQ(l.datas, 13);
    for (uint32_t i = 0; i < l.datas; i++) {
        uint32_t place = get(file + rel + 8 * (l.locals + i));
        uint32_t was = get(file + l.piece[LOAD_DATA].from + place);
        CHECK_EQ(at(DATA_AT + place), was < text ? BASE + was : DATA_AT + (was - linked));
    }
    unsigned labels = 0;
    for (uint32_t i = 3; i < l.piece[LOAD_TABLE].len / 8; i++) {
        uint32_t is = at(l.table_at + 8 * i), was = get(file + l.piece[LOAD_TABLE].from + 8 * i);
        CHECK(in(l.mem.code, is) || in(l.mem.data, is));
        bool named = false;
        for (uint32_t k = 0; k < l.locals; k++)
            named |= get(file + rel + 8 * k) >> 2 == i;
        if (!named) {
            labels++;
            CHECK_EQ(is, BASE + was);
            CHECK(is & 1);
        }
    }
    CHECK_EQ(labels, want_labels);
    // What the program says of itself: three strings in a row, reached through data.
    static const char *const NAMES[] = { "one", "two", "three" };
    unsigned found = 0;
    for (uint32_t a = DATA_AT; a + 12 <= DATA_AT + l.piece[LOAD_DATA].len; a += 4) {
        bool all = true;
        for (int k = 0; k < 3 && all; k++) {
            uint32_t s = at(a + 4 * (uint32_t)k);
            all = s >= DATA_AT && s < l.table_at && !strcmp((char *)arena + (s - BASE), NAMES[k]);
        }
        found += all;
    }
    CHECK_EQ(found, 1);
}

TEST(tables) {
    compare("tables-O0", 1);
    compare("tables-O2", 1);
}

TEST(room) {
    read_file("tables-O2");
    uint32_t bytes = 32;
    while (lay_in(bytes) && bytes < sizeof arena)
        bytes += 32;
    CHECK(says(lay_in(bytes - 32), "the program needs more memory"));
    CHECK(bytes > LOAD_STACK + file_len && bytes < LOAD_STACK + file_len + 2048);
    CHECK(!lay_in(bytes));
    CHECK(l.heap + 8 * (l.locals + l.datas) <= l.stack_low);
    CHECK_EQ(load(), 0);
    for (uint32_t b = 0; b < 1024; b += 32)
        CHECK(lay_in(b) != NULL);
    CHECK(lay_in(sizeof arena - 8) != NULL);            // not on the MPU's step
}

#define NOT_OURS   "not a program file"
#define NOT_BOARD  "not a program for this board"
#define DAMAGED    "the program file is damaged"
#define LIBRARY    "the program needs a library that isn't in it"
#define HIDDEN     "the program file has names in it: compile with -fvisibility=hidden"
#define MEMORY     "the program needs more memory"

static void put32(size_t where, uint32_t v) {
    memcpy(file + where, &v, 4);
}

TEST(each_field_spoiled) {
    static const struct { uint16_t where; uint8_t bytes; uint32_t v; const char *why; } S[] = {
        { 0, 1, 'y', NOT_OURS }, { VERSION, 1, 5, "the program file is of another version" },
        { VERSION, 1, 7, "the program file is of another version" },
        { TYPE, 1, 2, NOT_BOARD }, { ARCH, 2, 1, NOT_BOARD }, { SEPARATE, 1, 0, NOT_BOARD },
        { LIBRARIES, 2, 1, LIBRARY }, { IMPORTS, 4, 2, LIBRARY }, { IMPORTS, 4, 0, LIBRARY },
        { COPY_RELOCS, 4, 1, LIBRARY },
        { SYMBOL_RELOCS, 4, 1, HIDDEN }, { EXPORTS, 4, 2, HIDDEN }, { EXPORTS, 4, 0, HIDDEN },
        { INIT, 4, 4, DAMAGED }, { GOT_PLT, 4, 8, DAMAGED }, { ALIGN, 1, 8, DAMAGED },
        { CODE, 4, 0, DAMAGED }, { CODE, 4, 0xFFFFFFFF, DAMAGED }, { CODE, 4, 0x7FFFFFFF, DAMAGED },
        { DATA, 4, 0xFFFFFFFF, DAMAGED }, { DATA, 4, 0xFFFFFFFC, DAMAGED }, { PLT, 4, 0xFFFFFFFF, DAMAGED },
        { BSS, 4, 0xFFFFFFFC, MEMORY }, { BSS, 4, 401, DAMAGED },
        { ENTRY, 4, 0, DAMAGED }, { ENTRY, 4, 60, DAMAGED }, { ENTRY, 4, 0xFFFFFFFF, DAMAGED },
        { ENTRY, 4, 561, DAMAGED },
        { GOT, 4, 124, DAMAGED }, { GOT, 4, 116, DAMAGED },
        { GOT, 4, 0xFFFFFFF8, DAMAGED }, { GOT, 4, 128, DAMAGED },
        { ARCH_AT, 4, 0, DAMAGED }, { ARCH_AT, 4, 143, DAMAGED }, { ARCH_AT, 4, 0xFFFFFFFF, DAMAGED },
        { RELOCS_AT, 4, 0, DAMAGED }, { RELOCS_AT, 4, 0xFFFFFFFF, DAMAGED },
        { TEXT_AT, 4, 0, DAMAGED }, { TEXT_AT, 4, 0xFFFFFFFF, DAMAGED },
        { LOCAL_RELOCS, 4, 0xFFFFFFFF, DAMAGED }, { LOCAL_RELOCS, 4, 0x20000000, DAMAGED },
        { DATA_RELOCS, 4, 0xFFFFFFFF, DAMAGED },
        { STACK, 4, 0xFFFFFFFE, MEMORY }, { STACK, 4, 1u << 20, MEMORY },
        { HEAP, 4, 0, NULL }, { HEAP, 4, 0x7FFFFFFF, NULL },            // not looked at
        { CONSTANTS, 4, 0xFFFFFFFC, DAMAGED }, { CONSTANTS, 4, 212, DAMAGED }, { CONSTANTS, 4, 2, DAMAGED },
        { CONSTANTS, 4, 208, NULL },
        { DATA_ALIGN, 4, 0, DAMAGED }, { DATA_ALIGN, 4, 3, DAMAGED }, { DATA_ALIGN, 4, 8192, DAMAGED },
        { DATA_PHASE, 4, 64, DAMAGED }, { DATA_PHASE, 4, 2, DAMAGED },
        { DATA_ALIGN, 4, 96, DAMAGED }, { DATA_ALIGN, 4, 4096, NULL },
        { DEBUG_AT, 4, 200, DAMAGED }, { DEBUG_AT, 4, 0xFFFFFFFF, DAMAGED },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        read_file("tables-O2");
        memcpy(file + S[i].where, &S[i].v, S[i].bytes);
        const char *why = lay();
        if (!says(why, S[i].why)) {
            fprintf(stderr, "at %u, %#x: %s\n", S[i].where, S[i].v, why ? why : "taken");
            CHECK(!"another answer");
        }
    }
    read_file("tables-O2");
    const char *why;
    uint32_t len;
    CHECK_EQ(load_more_at(file, 1ull << 32, &len, &why), 0);
    CHECK(says(why, "the program file is too large"));
    // Data off its words, and a length that puts the table on one again.
    put32(DATA_PHASE, 2);
    put32(DATA, get(file + DATA) - 2);
    CHECK(says(lay(), DAMAGED));
    read_file("tables-O2");
    CHECK(load_layout(&l, file, file + get(file + ARCH_AT), file_len, (core1_span_t){ BASE, BASE - 4096 },
                      ROUTINE, ARGS) != NULL);
    file_len = 100;
    CHECK(says(lay(), NOT_OURS));
    read_file("tables-O2");
    file_len -= 4;                      // cut short
    CHECK(says(lay(), DAMAGED));
}

TEST(architecture_section) {
    static const struct { uint8_t where, v; const char *why; } S[] = {
        { 0, 11, DAMAGED }, { 2, 1, DAMAGED }, { 5, 0, DAMAGED },
        { 8, 3, "the program needs hardware it can't have" }, { 8, 4, "the program needs hardware it can't have" },
        { 11, 128, "the program needs hardware it can't have" }, { 8, 0, NULL },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        read_file("hello-O2");
        file[get(file + ARCH_AT) + S[i].where] = S[i].v;
        CHECK(says(lay(), S[i].why));
    }
}

TEST(stack_wishes) {
    static const struct { uint32_t wish, got; } S[] = {
        { 0, LOAD_STACK_MIN }, { 100, LOAD_STACK_MIN }, { 10000, 10000 }, { 10001, 10008 }, { 0xFFFFFFFF, LOAD_STACK },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        read_file("hello-O2");
        put32(STACK, S[i].wish);
        CHECK(!lay());
        CHECK_EQ(l.stack_top - l.stack_low, S[i].got);
    }
}

// Tables that lie: refused, or without effect outside the program's own data.
TEST(relocations_spoiled) {
    enum { LOCAL = 0, DATAS = 11 * 8 }; // tables-O2 has 11 local ones, then those of the data
    static const struct { uint32_t where, v; } S[] = {
        { LOCAL, 3u << 2 | 2 }, { LOCAL, 3u << 2 | 3 }, { LOCAL, 2u << 2 | 1 }, { LOCAL, 0 },
        { LOCAL, 15u << 2 | 1 }, { LOCAL, 0xFFFFFFFD }, { LOCAL + 4, 0xFFFFFFFF },
        { DATAS, 0xFFFFFFFC }, { DATAS, 208 }, { DATAS, 205 }, { DATAS + 4, 2 }, { DATAS + 4, 3 },
        { DATAS + 4, 0xFFFFFFFC }, { DATAS + 4, 0xFFFFFFFD },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        read_file("tables-O2");
        CHECK(!lay());
        put32(l.piece[LOAD_RELOCS].from + S[i].where, S[i].v);
        CHECK_EQ(load(), 1);
    }
}

// The tables by hand: the last places and targets there are, and one more.
TEST(edges) {
    uint32_t table[8], rel[4];
    _Alignas(4) uint8_t data[12];
    load_fix_t f = { .table = table, .data = data, .relocs = rel, .entries = 4, .locals = 1, .datas = 1,
                     .text = 100, .data_len = 11, .region = 40, .text_at = 0x1000, .data_at = 0x3000 };
    static const struct { uint32_t r[4]; int rc; uint32_t entry, word; } E[] = {
        { { 3 << 2, 99, 4, 40 << 2 | 1 }, 0, 0x1063, 0x3028 },
        { { 3 << 2 | 1, 40, 7, 8 << 2 | 1 }, 0, 0x3028, 0x3008 },       // a place that isn't on a word
        { { 3 << 2 | 1, 0, 0, 99 << 2 }, 0, 0x3000, 0x1063 },
        { { 3 << 2, 100, 0, 1 }, 1, 0, 0 }, { { 3 << 2 | 1, 41, 0, 1 }, 1, 0, 0 },
        { { 4 << 2, 0, 0, 1 }, 1, 0, 0 }, { { 2 << 2, 0, 0, 1 }, 1, 0, 0 },
        { { 3 << 2, 0, 8, 1 }, 1, 0, 0 }, { { 3 << 2, 0, 0, 100 << 2 }, 1, 0, 0 },
    };
    for (size_t i = 0; i < sizeof E / sizeof *E; i++) {
        memset(table, 0, sizeof table);
        memset(data, 0xEE, sizeof data);
        memcpy(rel, E[i].r, sizeof rel);
        CHECK_EQ(load_fix(&f), E[i].rc);
        CHECK_EQ(data[11], 0xEE);
        if (!E[i].rc) {
            CHECK_EQ(table[6], E[i].entry);
            CHECK_EQ(get(data + E[i].r[2]), E[i].word);
            CHECK_EQ(rel[0] | rel[1] | rel[2] | rel[3], 0);
        }
    }
    f.data_len = 3;                     // no room for one word
    memcpy(rel, E[0].r, sizeof rel);
    CHECK_EQ(load_fix(&f), 1);

    // Labels: from entry 3 on, an offset into the code; the second word of an entry is never touched.
    static const uint32_t L[] = { 5, 5, 5, 99, 100, 0, 1 };
    uint32_t labels[14];
    for (int i = 0; i < 14; i++)
        labels[i] = L[i / 2];
    f = (load_fix_t){ .table = labels, .relocs = rel, .entries = 7, .text = 100, .text_at = 0x1000 };
    CHECK_EQ(load_fix(&f), 0);
    for (int i = 0; i < 7; i++) {
        CHECK_EQ(labels[2 * i], i == 3 ? 0x1063 : i == 6 ? 0x1001 : L[i]);
        CHECK_EQ(labels[2 * i + 1], L[i]);
    }
}

// The arena for the heap a program asks for: it gets that much, or a little more, wherever its parts end.
TEST(heap_wishes) {
    static const char *const FILES[] = { "hello-O2", "tables-O2" };
    static const uint32_t HEAPS[] = { 0, 1, 40, 5000, 4096, 65536, 100001 }, MB8 = 8u << 20;
    for (int f = 0; f < 2; f++)
        for (size_t i = 0; i < sizeof HEAPS / sizeof *HEAPS; i++)
            for (int k = 0; k < 4; k++) {
                read_file(FILES[f]);
                CHECK_EQ(load_wish(file, file, file_len, ROUTINE, ARGS, MB8), 0);       // it asks for nothing
                put32(HEAP, HEAPS[i]);
                put32(STACK, k & 1 ? 10001 : 0xFFFFFFFF);
                if (k & 2) {
                    put32(DATA_ALIGN, 4096);
                    put32(DATA_PHASE, 8);
                }
                uint32_t n = load_wish(file, file, file_len, ROUTINE, ARGS, MB8);
                CHECK(n && n % 4096 == 0 && n <= sizeof arena);
                CHECK(!lay_in(n));
                CHECK(l.stack_low - l.heap >= HEAPS[i] && l.stack_low - l.heap < HEAPS[i] + 16384);
            }
    read_file("hello-O2");
    put32(HEAP, 0xFFFFFFFE);
    CHECK_EQ(load_wish(file, file, file_len, ROUTINE, ARGS, MB8), MB8);
    put32(CODE, 0xFFFFFFFF);
    put32(BSS, 0xFFFFFFFF);
    put32(DATA_RELOCS, 0xFFFFFFFF);
    CHECK_EQ(load_wish(file, file, file_len, ROUTINE, ARGS, MB8), MB8);
    file[VERSION] = 5;
    CHECK_EQ(load_wish(file, file, file_len, ROUTINE, ARGS, MB8), 0);
    file[0] = 'Z';
    CHECK_EQ(load_wish(file, file, file_len, ROUTINE, ARGS, MB8), 0);
}

// Constants followed by data that asks for an alignment: data gets it, and stays their neighbour.
TEST(constants_and_data) {
    static const struct { uint32_t constants, align, phase; } S[] = {
        { 16, 8, 0 }, { 20, 8, 4 }, { 208, 64, 48 }, { 4, 4096, 8 }, { 200, 4096, 4 }, { 16, 1, 0 },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        read_file("tables-O2");
        put32(CONSTANTS, S[i].constants);
        put32(DATA_ALIGN, S[i].align);
        put32(DATA_PHASE, S[i].phase);
        CHECK(!lay());
        CHECK_EQ((DATA_AT + S[i].constants) % S[i].align, S[i].phase);
        CHECK(DATA_AT >= l.mem.data.start && DATA_AT - l.mem.data.start < S[i].align);
        CHECK_EQ(load(), 0);
    }
}

TEST_MAIN(
    RUN(hello);
    RUN(a_large_bss);
    RUN(tables);
    RUN(room);
    RUN(each_field_spoiled);
    RUN(architecture_section);
    RUN(stack_wishes);
    RUN(relocations_spoiled);
    RUN(edges);
    RUN(heap_wishes);
    RUN(constants_and_data);
)
