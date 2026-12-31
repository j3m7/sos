// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/load_elf.c and load_fix.c: a native program that is an ELF file (docs/design/program-file.md), with files that
// GCC made (tests/data/native), and with each part of one spoiled.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "native/load.h"

#include "test.h"

#define BASE    0x11200020u             // the arena: on a grain, and on nothing larger
#define ROUTINE 600u
#define ARGS    512u

enum { TYPE = 16, MACHINE = 18, ENTRY = 24, SEGMENTS_AT = 28, FLAGS = 36, SEGMENTS = 44 };     // the header's fields
enum { S_TYPE = 0, S_FROM = 4, S_AT = 8, S_FILE = 16, S_MEMORY = 20, S_FLAGS = 24, S_ALIGN = 28 };
enum { LOAD = 1, DYNAMIC = 2, INTERPRETER = 3, NOTE = 4, THREAD = 7, STACK = 0x6474e551 };

#define DAMAGED "the program file is damaged"
#define NOT_OURS "the program isn't built for SOS"

static uint8_t file[16384];
static size_t file_len;
static _Alignas(4096) uint8_t arena[256 * 1024 + 32];
static load_t l;

static uint32_t get(uint32_t at) {
    uint32_t v;
    memcpy(&v, file + at, 4);
    return v;
}

static void put(uint32_t at, uint32_t v) { memcpy(file + at, &v, 4); }

static void put2(uint32_t at, uint16_t v) { memcpy(file + at, &v, 2); }

static void read_file(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", NATIVE_DATA, name);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    memset(file, 0, sizeof file);
    file_len = f ? fread(file, 1, sizeof file, f) : 0;
    if (f)
        fclose(f);
    CHECK(file_len > LOAD_HEAD && file_len < sizeof file);
}

// Where the n-th program header of a type is in the file; 0: none.
static uint32_t seg(uint32_t type, int n) {
    for (uint32_t i = 0; i < file[SEGMENTS]; i++)
        if (get(52 + 32 * i) == type && n-- == 0)
            return 52 + 32 * i;
    CHECK(false);
    return 52;
}

static uint8_t more[LOAD_MORE];
static const char *lay_in(uint32_t bytes) {
    const char *why;
    uint8_t head[LOAD_HEAD] = {0};
    memcpy(head, file, file_len < sizeof head ? file_len : sizeof head);
    memset(more, 0, sizeof more);
    uint32_t len, at = load_more_at(head, file_len, &len, &why);
    if (!at)
        return why;
    CHECK(len <= sizeof more && (uint64_t)at + len <= file_len);
    memcpy(more, file + at, len);
    return load_layout(&l, head, more, file_len, (core1_span_t){ BASE, BASE + bytes }, ROUTINE, ARGS);
}

static const char *lay(void) { return lay_in(sizeof arena - 32); }

static uint8_t *place(uint32_t address) { return arena + 32 + (address - BASE); }

static int load_all(uint8_t *before) {      // `before`: a copy of it all, just before the routine
    memset(arena, 0, sizeof arena);
    for (int i = 0; i < LOAD_PIECES; i++) {
        CHECK((uint64_t)l.piece[i].from + l.piece[i].len <= file_len);
        if (l.piece[i].len) {
            CHECK(l.piece[i].to >= BASE && l.piece[i].to + (uint64_t)l.piece[i].len <= l.heap);
            memcpy(place(l.piece[i].to), file + l.piece[i].from, l.piece[i].len);
        }
    }
    if (before)
        memcpy(before, arena, sizeof arena);
    load_fix_t f = load_fixes(&l, arena + 32);
    return load_fix(&f);
}

static int load(void) { return load_all(NULL); }

static bool says(const char *want) {
    const char *why = lay();
    if (want ? why && !strcmp(why, want) : !why)
        return true;
    printf("    said: %s\n", why ? why : "(nothing)");
    return false;
}

static uint32_t word(uint32_t address) {
    uint32_t v;
    memcpy(&v, place(address), 4);
    return v;
}

// Every relocation of the file, looked up by the test itself: the word the linker wrote, moved.
static unsigned relocations_right(void) {
    uint32_t d = seg(DYNAMIC, 0), from = get(d + S_FROM), rel = 0, bytes = 0, text = seg(LOAD, 0), data = seg(LOAD, 1);
    for (uint32_t i = 0; i < get(d + S_FILE); i += 8) {
        if (get(from + i) == 17)
            rel = get(from + i + 4);
        if (get(from + i) == 18)
            bytes = get(from + i + 4);
    }
    CHECK(rel < get(text + S_FILE));
    for (uint32_t i = 0; i < bytes; i += 8) {
        uint32_t at = get(rel + i), was = get(at - get(data + S_AT) + get(data + S_FROM));
        CHECK_EQ(get(rel + i + 4), 23);
        CHECK_EQ(word(l.elf.base + at), l.elf.base + was);
    }
    return bytes / 8;
}

TEST(files_of_gcc) {
    static const struct { const char *name; unsigned relocations, align; } F[] = {
        { "hello.elf", 0, 32 }, { "args.elf", 0, 32 }, { "tables.elf", 13, 64 },
    };
    for (unsigned i = 0; i < sizeof F / sizeof *F; i++) {
        read_file(F[i].name);
        CHECK(says(NULL));
        CHECK_EQ(l.mem.code.start, BASE);
        CHECK_EQ(l.mem.code.end, l.mem.data.start);
        CHECK_EQ(l.mem.code.end % 32, 0);
        CHECK_EQ(l.mem.data.end, BASE + sizeof arena - 32);
        CHECK_EQ(l.routine_at, BASE);
        CHECK(l.elf.base >= BASE + ROUTINE && l.elf.base % F[i].align == 0);
        CHECK_EQ(l.entry, l.elf.base + get(ENTRY));
        CHECK(l.entry & 1);
        CHECK_EQ(l.table_at, 0);
        CHECK_EQ(l.stack_top, BASE + sizeof arena - 32 - ARGS);
        CHECK_EQ(l.stack_top - l.stack_low, LOAD_STACK);
        CHECK_EQ(load(), 0);
        CHECK_EQ(relocations_right(), F[i].relocations);
        CHECK(!memcmp(place(l.elf.base), file, get(seg(LOAD, 0) + S_FILE)));       // the code as it was
    }
}

// What the header says, one lie at a time.
TEST(headers) {
    static const struct { uint32_t at, v; uint8_t bytes; const char *says; } E[] = {
        { 0, 'x', 1, "not a program file" },
        { 4, 2, 1, "not a program for this board" },
        { 5, 2, 1, "not a program for this board" },
        { MACHINE, 62, 2, "not a program for this board" },
        { FLAGS, 0x04000000, 4, "not a program for this board" },
        { 7, 65, 1, NOT_OURS },                 // FDPIC
        { 7, 3, 1, NOT_OURS },
        { TYPE, 2, 2, "the program can't be moved: link it with -pie" },
        { TYPE, 1, 2, "the program can't be moved: link it with -pie" },
        { 6, 0, 1, DAMAGED },
        { 20, 2, 4, DAMAGED },
        { SEGMENTS_AT, 56, 4, DAMAGED },
        { SEGMENTS_AT, 0xfffffff0, 4, DAMAGED },
        { 42, 31, 2, DAMAGED },
        { SEGMENTS, 0, 2, DAMAGED },
        { SEGMENTS, 13, 2, DAMAGED },
        { SEGMENTS, 0xffff, 2, DAMAGED },
        { ENTRY, 0, 4, DAMAGED },
        { ENTRY, 0x100, 4, DAMAGED },           // no Thumb bit
        { ENTRY, 0xffffffff, 4, DAMAGED },
    };
    for (unsigned i = 0; i < sizeof E / sizeof *E; i++) {
        read_file("hello.elf");
        memcpy(file + E[i].at, &E[i].v, E[i].bytes);
        if (!says(E[i].says))
            CHECK_EQ(i, 9999u);
    }
    read_file("hello.elf");
    put(ENTRY, get(seg(LOAD, 1) + S_AT) | 1);   // in the data
    CHECK(says(DAMAGED));
    const char *why;
    uint32_t len;
    read_file("hello.elf");
    CHECK_EQ(load_more_at(file, 1ull << 32, &len, &why), 0);
    CHECK(!strcmp(why, "the program file is too large"));
}

TEST(notes) {
    read_file("hello.elf");
    uint32_t s = seg(NOTE, 0), n = get(s + S_FROM);
    static const struct { uint32_t at, v; const char *says; } E[] = {
        { 0, 5, NOT_OURS }, { 4, 8, NOT_OURS }, { 8, 2, NOT_OURS }, { 12, 0x00554e47, NOT_OURS },
        { 16, 0, "the program is built for another version of SOS" },
        { 16, 2, "the program is built for another version of SOS" },
        { 24, 1, "the program is built for another version of SOS" },
        { 20, 4096, NULL },
    };
    for (unsigned i = 0; i < sizeof E / sizeof *E; i++) {
        read_file("hello.elf");
        put(n + E[i].at, E[i].v);
        CHECK(says(E[i].says));
    }
    read_file("hello.elf");
    put(s + S_TYPE, 0);
    CHECK(says(NOT_OURS));
    read_file("hello.elf");
    put(s + S_FILE, 32);                        // another's
    CHECK(says(NOT_OURS));
    read_file("hello.elf");
    put(s + S_FROM, (uint32_t)file_len - 27);
    CHECK(says(DAMAGED));
    put(s + S_FROM, 0xfffffff0);
    CHECK(says(DAMAGED));
    put(s + S_FROM, 0);
    CHECK(says(NOT_OURS));
}

TEST(segments) {
    read_file("tables.elf");
    uint32_t t = seg(LOAD, 0), d = seg(LOAD, 1), y = seg(DYNAMIC, 0), k = seg(STACK, 0);
    uint32_t text = get(t + S_FILE), data = get(d + S_AT);
    const struct { uint32_t at, v; const char *says; } E[] = {
        { k + S_TYPE, INTERPRETER, "the program needs a library that isn't in it" },
        { k + S_TYPE, THREAD, "the program has thread-local data" },
        { t + S_FLAGS, 7, "the program has code that can be written" },
        { d + S_FLAGS, 7, "the program has code that can be written" },
        { d + S_FLAGS, 4, DAMAGED },            // no .bss outside data
        { t + S_FLAGS, 4, DAMAGED },            // the entry doesn't run
        { t + S_FLAGS, 6, DAMAGED },            // no code at all
        { t + S_ALIGN, 65536, "the program asks for an alignment over 4096: link it with -z max-page-size=32" },
        { t + S_ALIGN, 48, DAMAGED },
        { t + S_AT, 32, DAMAGED },
        { t + S_FILE, text - 4, DAMAGED },      // less in the file than in memory
        { t + S_MEMORY, text - 4, DAMAGED },
        { d + S_AT, text - 4, DAMAGED },        // over each other
        { d + S_AT, text, "the program's data is too close to its code: link it with -z max-page-size=32" },
        { d + S_AT, 0xfffffff0, DAMAGED },
        { d + S_FROM, 0xfffffff0, DAMAGED },
        { d + S_FILE, 0xffffffff, DAMAGED },
        { d + S_FILE, get(d + S_MEMORY) + 1, DAMAGED },
        { d + S_MEMORY, 0xf0000000, "the program needs more memory" },
        { d + S_MEMORY, 0xffffffff, DAMAGED },
        { y + S_AT, data + 2, DAMAGED },
        { y + S_AT, 0xfffffff8, DAMAGED },
        { y + S_AT, text - 8, DAMAGED },        // half in the code
        { y + S_AT, data + get(d + S_FILE), DAMAGED },      // in .bss
        { y + S_FILE, 12, DAMAGED },
        { y + S_FILE, 0xfffffff8, DAMAGED },
        { k + S_MEMORY, 0xffffffff, "the program needs more memory" },
        { k + S_MEMORY, 0, NULL },
        { y + S_TYPE, 0x12345678, NULL },       // unknown: not our business
    };
    for (unsigned i = 0; i < sizeof E / sizeof *E; i++) {
        read_file("tables.elf");
        put(E[i].at, E[i].v);
        if (!says(E[i].says))
            CHECK_EQ(i, 9999u);
    }
}

TEST(stacks_and_heaps) {
    read_file("tables.elf");
    uint32_t k = seg(STACK, 0), n = get(seg(NOTE, 0) + S_FROM), end = get(seg(LOAD, 1) + S_AT) + get(seg(LOAD, 1) + S_MEMORY);
    static const struct { uint32_t asks, gets; } S[] = { { 0, LOAD_STACK }, { 1, LOAD_STACK_MIN }, { 8193, 8200 }, { 65536, 65536 } };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        put(k + S_MEMORY, S[i].asks);
        CHECK(says(NULL));
        CHECK_EQ(l.stack_top - l.stack_low, S[i].gets);
    }
    put(k + S_MEMORY, 0);
    const uint32_t most = 8u << 20;
    CHECK(says(NULL));
    CHECK_EQ(load_wish(file, more, file_len, ROUTINE, ARGS, most), 0);     // it asks for nothing
    // What it asks for is enough wherever the arena lies, with every alignment, and no more than that costs.
    for (uint32_t align = 1; align <= 4096; align *= 2)
        for (uint32_t heap = 1; heap < 200000; heap = heap * 3 + 5) {
            put(seg(LOAD, 1) + S_ALIGN, align);
            put(n + 20, heap);
            CHECK(says(NULL));
            uint32_t bytes = load_wish(file, more, file_len, ROUTINE, ARGS, most), step = align < 32 ? 32 : align;
            CHECK(bytes % 4096 == 0 && bytes <= ROUTINE + step + end + heap + LOAD_STACK + ARGS + 64 + 4096);
            for (uint32_t at = 0x11000000; at < 0x11001000; at += 480) {
                CHECK(!load_layout(&l, file, more, file_len, (core1_span_t){ at, at + bytes }, ROUTINE, ARGS));
                CHECK(l.stack_low - l.heap >= heap && l.elf.base % step == 0);
            }
        }
    put(n + 20, 0xffffffff);
    CHECK(says(NULL));
    CHECK_EQ(load_wish(file, more, file_len, ROUTINE, ARGS, most), most);
    read_file("tables.elf");
    bool fits = false;                          // from nothing up: refused, then never again
    for (uint32_t bytes = 0; bytes < 64 * 1024; bytes += 32) {
        const char *why = lay_in(bytes);
        CHECK(fits ? !why : !why || !strcmp(why, "the program needs more memory"));
        fits = !why;
    }
    CHECK(fits);
}

// The dynamic section and the relocations: "damaged" from the routine, and nothing written outside the data.
static int spoiled(uint32_t at, uint32_t v) {
    read_file("tables.elf");
    put(at, v);
    CHECK(says(NULL));
    int rc = load();
    CHECK(!memcmp(place(l.elf.base), file, get(seg(LOAD, 0) + S_FILE)));
    return rc;
}

TEST(tables) {
    read_file("tables.elf");
    uint32_t y = seg(DYNAMIC, 0), from = get(y + S_FROM), rel = 0, tag[40] = {0};
    for (uint32_t i = 0; i < get(y + S_FILE); i += 8)
        if (get(from + i) < 40)
            tag[get(from + i)] = from + i;
    rel = get(tag[17] + 4);
    uint32_t text = get(seg(LOAD, 0) + S_FILE), d = seg(LOAD, 1), data = get(d + S_AT), end = data + get(d + S_MEMORY);
    uint32_t data_file = data + get(d + S_FILE);
    CHECK(tag[17] && tag[18] && tag[19]);
    const struct { uint32_t at, v; int rc; } E[] = {
        { tag[17] + 4, 0xfffffff8, 1 }, { tag[17] + 4, text, 1 }, { tag[17] + 4, text - 8, 1 }, { tag[17] + 4, rel + 2, 1 },
        { tag[17] + 4, data_file, 1 }, { tag[17] + 4, end, 1 },
        { tag[18] + 4, 0xfffffff8, 1 }, { tag[18] + 4, 12, 1 }, { tag[18] + 4, text - rel + 8, 1 }, { tag[18] + 4, 0, 0 },
        { tag[19] + 4, 12, 1 }, { tag[19] + 4, 0, 1 },
        { tag[21], 1, 1 }, { tag[21], 7, 1 }, { tag[21], 22, 1 },       // DT_DEBUG made another
        { tag[21], 36, 1 }, { tag[21], 0x6000000f, 1 }, { tag[21], 0x60000012, 1 }, { tag[21], 0x60000013, 0 },    // packed tables
        { tag[21], 0x6fffe000, 1 }, { tag[21], 0x6fffe003, 1 }, { tag[21], 0x6fffe004, 0 },
        { tag[21] + 4, 77, 0 },
        { rel + 4, 2, 1 }, { rel + 4, 23 | 1 << 8, 1 }, { rel + 4, 0, 1 }, { rel + 4, 21, 1 },
        { rel, 0, 1 }, { rel, data - 1, 1 }, { rel, data - 4, 1 }, { rel, end - 3, 1 }, { rel, 0xfffffffc, 1 },
        { rel, end - 4, 0 }, { rel, data, 0 }, { rel, data + 1, 0 },
    };
    for (unsigned i = 0; i < sizeof E / sizeof *E; i++)
        if (spoiled(E[i].at, E[i].v) != E[i].rc)
            CHECK_EQ(i, 9999u);
    // At the routine, at what lies over the program's data (heap, stack with the routine's own description, arguments).
    read_file("tables.elf");
    CHECK(says(NULL));
    const uint32_t aims[] = { l.routine_at, l.heap, l.stack_low, l.stack_top - 8, l.stack_top - 64, l.stack_top, l.mem.data.end - 4,
                              l.elf.base + rel, l.elf.base + rel + 8, l.entry & ~1u };
    for (unsigned i = 0; i < sizeof aims / sizeof *aims; i++) {
        put(rel, aims[i] - l.elf.base);
        CHECK(says(NULL));
        CHECK_EQ(load(), 1);
    }
    // The table itself in the data, and its first entry changes the one after: refused, with nothing written outside.
    read_file("tables.elf");
    uint32_t in_data = get(y + S_AT) + 96;      // behind the dynamic section's last entry, where it has room
    CHECK_EQ(get(from + 88), 0);
    put(tag[17] + 4, in_data);
    put(tag[18] + 4, 16);
    uint32_t f = get(d + S_FROM) + (in_data - data);
    put(f, in_data + 8), put(f + 4, 23), put(f + 8, data), put(f + 12, 23);
    CHECK(says(NULL));
    CHECK_EQ(load(), 1);
    put(f, data);                               // the same without the trick
    CHECK_EQ(load(), 0);
    // A table that doesn't lie whole where it must is refused before the first word of it is used.
    static uint8_t before[sizeof arena];
    for (int part = 0; part < 2; part++) {
        read_file("tables.elf");
        uint32_t bytes = get(tag[18] + 4);
        if (part) {                             // the last entries of the data's part of the file
            put(tag[17] + 4, data_file - 16);
            uint32_t last = get(d + S_FROM) + get(d + S_FILE) - 16;
            put(last, data), put(last + 4, 23), put(last + 8, data + 4), put(last + 12, 23);
            bytes = 16;
        } else {                                // the last ones before the end of the code's
            memmove(file + text - bytes, file + rel, bytes);
            put(tag[17] + 4, text - bytes);
        }
        for (uint32_t over = 0; over <= 8; over += 8) {
            put(tag[18] + 4, bytes + over);
            CHECK(says(NULL));
            CHECK_EQ(load_all(before), over != 0);
            CHECK_EQ(!memcmp(before, arena, sizeof arena), over != 0);
        }
    }
    // DT_FLAGS with DF_TEXTREL, and DT_PLTRELSZ, which may be 0.
    read_file("tables.elf");
    put(tag[21], 30);
    put(tag[21] + 4, 4);
    CHECK(says(NULL));
    CHECK_EQ(load(), 1);
    put(tag[21] + 4, 2);
    CHECK_EQ(load(), 0);
    put(tag[21], 2);
    CHECK_EQ(load(), 1);
    put(tag[21] + 4, 0);
    CHECK_EQ(load(), 0);
    // A table that writes over the dynamic section: its numbers were read before.
    read_file("tables.elf");
    put(rel, get(y + S_AT) + (tag[18] + 4 - from));
    CHECK(says(NULL));
    CHECK_EQ(load(), 0);
}

// Cut anywhere, a file is refused, and what is taken says the truth.
TEST(more_headers) {
    read_file("hello.elf");
    uint32_t n = seg(NOTE, 0), at = (uint32_t)(file_len + 3) & ~3u;
    memcpy(file + at, file + get(n + S_FROM), 28);      // out of the way of the headers
    memcpy(file + at + 28, file + at, 28);
    put(at + 28 + 16, 9);                       // the second one: of another version
    file_len = at + 56;
    put(n + S_FROM, at);
    CHECK(says(NULL));
    memcpy(file + seg(STACK, 0), file + n, 32);     // two notes: the first counts
    put(seg(NOTE, 1) + S_FROM, at + 28);
    CHECK(says(NULL));
    put(seg(NOTE, 0) + S_FROM, at + 28);
    CHECK(says("the program is built for another version of SOS"));
}

TEST(cut_off) {
    read_file("tables.elf");
    uint32_t d = seg(LOAD, 1), whole = get(d + S_FROM) + get(d + S_FILE);
    size_t len = file_len;
    for (file_len = 0; file_len < len; file_len++)
        CHECK_EQ(lay() == NULL, file_len >= whole);
}

static void segment(unsigned i, uint32_t type, uint32_t from, uint32_t at, uint32_t bytes, uint32_t memory, uint32_t flags) {
    const uint32_t s[8] = { type, from, at, at, bytes, memory, flags, 32 };
    memcpy(file + 52 + 32 * i, s, sizeof s);
}

// Other linkers' files: constants apart from the code, two parts of data, or no data at all.
TEST(other_layouts) {
    read_file("hello.elf");
    uint32_t n = get(seg(NOTE, 0) + S_FROM);
    memmove(file + 0x400, file + n, 28);
    memset(file + 52, 0, 32 * 12);
    put2(SEGMENTS, 6);
    put(ENTRY, 0x521);
    file_len = 0x1000;
    segment(0, LOAD, 0, 0, 0x480, 0x480, 4);
    segment(1, LOAD, 0x500, 0x500, 0x80, 0x80, 5);
    segment(2, LOAD, 0x600, 0x600, 0x20, 0x20, 4);
    segment(3, LOAD, 0x700, 0x640, 0x40, 0x80, 6);
    segment(4, NOTE, 0x400, 0x400, 28, 28, 4);
    CHECK(says(NULL));
    CHECK_EQ(l.mem.data.start, l.elf.base + 0x640);
    CHECK_EQ(l.heap, l.elf.base + 0x6c0);
    CHECK_EQ(load(), 0);                        // no dynamic section: nothing to do
    put(ENTRY, 0x5a1);                          // between two parts
    CHECK(says(DAMAGED));
    put(ENTRY, 0x521);
    segment(5, LOAD, 0x800, 0x700, 0x40, 0x100, 6);
    CHECK(says(DAMAGED));                       // five
    put2(SEGMENTS, 7);
    segment(2, 0, 0, 0, 0, 0, 0);
    static const struct { uint32_t at; const char *says; } D[] = {      // the dynamic section, in each part and between them
        { 0x440, NULL }, { 0x460, NULL }, { 0x464, DAMAGED }, { 0x4a0, DAMAGED }, { 0x540, NULL }, { 0x5a0, DAMAGED },
        { 0x640, NULL }, { 0x660, NULL }, { 0x680, DAMAGED }, { 0x700, NULL }, { 0x720, NULL }, { 0x728, DAMAGED },
        { 0x740, DAMAGED }, { 0x7e0, DAMAGED }, { 0xfffffff0, DAMAGED },
    };
    for (unsigned i = 0; i < sizeof D / sizeof *D; i++) {
        segment(6, DYNAMIC, 0, D[i].at, 0x20, 0x20, 6);
        if (!says(D[i].says))
            CHECK_EQ(D[i].at, 0);
    }
    segment(6, 0, 0, 0, 0, 0, 0);
    segment(2, 0, 0, 0, 0, 0, 0);
    CHECK(says(NULL));
    CHECK_EQ(l.heap, l.elf.base + 0x800);
    segment(5, LOAD, 0x800, 0x700, 0x40, 0x40, 4);
    CHECK(says(DAMAGED));                       // constants after data
    segment(5, 0, 0, 0, 0, 0, 0);
    segment(3, 0, 0, 0, 0, 0, 0);
    CHECK(says(NULL));
    CHECK_EQ(l.mem.data.start, l.elf.base + 0x580);
    CHECK_EQ(load(), 0);
}

TEST_MAIN(
    RUN(files_of_gcc);
    RUN(headers);
    RUN(notes);
    RUN(segments);
    RUN(stacks_and_heaps);
    RUN(tables);
    RUN(more_headers);
    RUN(cut_off);
    RUN(other_layouts);
)
