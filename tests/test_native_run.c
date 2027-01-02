// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/run_call.c: what a native program's call asks for, with addresses that aren't its own among
// them, and how its arguments lie in its memory (docs/design/native.md §12.2, §12.4).

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "native/run.h"
#include "net/progconn_abi.h"

#include "test.h"

// A gap between code and data that no real layout has, so that "not across the two" is seen.
static const box_mem_t MEM = { .code = { 0x11200000, 0x11201000 }, .data = { 0x11202000, 0x11210000 } };

static native_look_t look(uint32_t number, uint32_t a, uint32_t b, uint32_t c) {
    return native_look(&MEM, number, (uint32_t[4]){ a, b, c, 0xdeadbeef });
}

static bool answers(native_look_t l, int32_t value) {
    return l.what == NATIVE_ANSWER && l.value == value;
}

TEST(numbers) {
    static const uint32_t UNKNOWN[] = { 0, 26, 29, 54, 100, 0x7fffffff, 0xffffffff };
    for (size_t i = 0; i < sizeof UNKNOWN / sizeof *UNKNOWN; i++)
        CHECK(answers(look(UNKNOWN[i], 1, 0x11202000, 4), -SOS_ENOSYS));
}

// Whatever the call and its words, a call that comes later too: nothing in the gap is named to anybody, nor anything that isn't
// its own. The words are addresses at the gap's edges and lengths, so that most of them mean something.
TEST(nothing_in_the_gap) {
    // The program's memory is there, as lseek's number is read from it, but for the gap: a look there ends this test.
    uint8_t *mine = (uint8_t *)(uintptr_t)MEM.code.start;
    const size_t whole = MEM.data.end - MEM.code.start;
    if (mmap(mine, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != mine ||
        mprotect(mine + 0x4000, 0x8000, PROT_NONE)) {
        CHECK(!"the program's memory");
        return;
    }
    box_mem_t m = MEM;
    m.gap = (core1_span_t){ 0x11204000, 0x1120c000 };
    unsigned seed = 7, named = 0, refused = 0;
    for (uint32_t i = 0; i < 1500000; i++) {
        uint32_t a[4];
        for (int k = 0; k < 4; k++) {
            seed = seed * 1103515245u + 12345u;
            const uint32_t r = seed >> 8, near = (r >> 4) % 64;
            const uint32_t of[8] = { m.gap.start - near, m.gap.start + near, m.gap.end - near, m.gap.end + near, near, 0x11202000 + near, r % 5000, SOS_HEAP_ASKS };
            a[k] = of[r % 8];
        }
        const native_look_t l = native_look(&m, i % 64, a);
        const uint32_t n = l.what == NATIVE_PRINT ? l.len : l.what == NATIVE_CLOCK || l.what == NATIVE_HEAP ? 8 : 0;
        const native_part_t parts[5] = { l.in[0], l.in[1], l.out, { l.at, n }, { l.use, l.use ? SOS_USE_BYTES : 0 } };
        refused += answers(l, -SOS_EFAULT);
        for (int k = 0; k < 5; k++) {
            if (!parts[k].len)
                continue;
            named++;
            const uint32_t at = parts[k].at, to = at + parts[k].len;
            if (to < at || (at < m.gap.end && to > m.gap.start) || at < m.code.start || to > m.data.end)
                CHECK(!"a call may name what isn't the program's");
        }
    }
    if (named < 50000 || refused < 50000)
        printf("%u named, %u refused\n", named, refused);
    CHECK(named >= 50000 && refused >= 50000);
    munmap(mine, whole);
}

// What each call sends core 0: its numbers, what goes along, and where an answer may go.
TEST(asks) {
    enum { D = 0x11202000, C = 0x11200000, END = 0x11210000 };
    static const struct {
        uint32_t number, a[4], arg[4], in[2][2], out[2];
    } S[] = {
        { SOS_CALL_OPEN, { C, 5, SOS_O_RDWR, 0644 }, { SOS_O_RDWR, 0644 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_OPEN, { D, 0, 0, 0 }, { 0 }, { { D, 0 } }, { 0 } },
        { SOS_CALL_OPEN, { END - 255, 255, 0, 0 }, { 0 }, { { END - 255, 255 } }, { 0 } },
        { SOS_CALL_CLOSE, { 3, 7, 7, 7 }, { 3 }, { { 0 } }, { 0 } },
        { SOS_CALL_FSYNC, { 3, 7, 7, 7 }, { 3 }, { { 0 } }, { 0 } },
        { SOS_CALL_FSETATTR, { 3, 0644, 7, 8 }, { 3, 0644, 7, 8 }, { { 0 } }, { 0 } },
        { SOS_CALL_UTIMENS, { C, 5, 7, 8 }, { 7, 8 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_READ, { 3, D, 100 }, { 3, 100 }, { { 0 } }, { D, 100 } },
        { SOS_CALL_READ, { 0, D, 0xe000 }, { 0, 4096 }, { { 0 } }, { D, 4096 } },
        { SOS_CALL_WRITE, { 3, C, 10 }, { 3 }, { { C, 10 } }, { 0 } },
        { SOS_CALL_WRITE, { 0xffffffff, D, 5000 }, { 0xffffffff }, { { D, 4096 } }, { 0 } },
        { SOS_CALL_FSTAT, { 4, D, 40 }, { 4, 40 }, { { 0 } }, { D, 40 } },
        { SOS_CALL_STAT, { C, 5, D, 48 }, { 48 }, { { C, 5 } }, { D, 48 } },
        { SOS_CALL_ACCESS, { C, 5, 4 }, { 4 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_UNLINK, { C, 5, 9, 9 }, { 0 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_RENAME, { C, 5, D, 255 }, { 5 }, { { C, 5 }, { D, 255 } }, { 0 } },
        { SOS_CALL_MKDIR, { C, 5, 0700 }, { 0700 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_RMDIR, { C, 5 }, { 0 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_KEEP, { C, 5, 1, 9 }, { 1 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_RENAME_AS, { C, 5, D, 7 | SOS_RENAME_NEW | SOS_RENAME_PERM(3) }, { 5, SOS_RENAME_NEW | SOS_RENAME_PERM(3) }, { { C, 5 }, { D, 10 } }, { 0 } },
        { SOS_CALL_RENAME_AS, { C, 5, D, 511 | SOS_RENAME_NEW }, { 5, SOS_RENAME_NEW }, { { C, 5 }, { D, 511 } }, { 0 } },
        { SOS_CALL_SETATTR_IF, { C, 5, D, 28 }, { 5 }, { { C, 5 }, { D, 28 } }, { 0 } },
        { SOS_CALL_TAKE_PERM, { C, 5, 4, 1 }, { 4, 1 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_UNLINK_IF, { C, 5, D, 12 }, { 5 }, { { C, 5 }, { D, 12 } }, { 0 } },
        { SOS_CALL_UNLINK_IF, { C, 5, D, 32 }, { 5 }, { { C, 5 }, { D, 32 } }, { 0 } },
        { SOS_CALL_MKDIR_STAT, { C, 5, 0700 | 48u << 16, D }, { 0700, 48 }, { { C, 5 } }, { D, 48 } },
        { SOS_CALL_PROGRESS, { C, 160, 7 }, { 7 }, { { C, 160 } }, { 0 } },
        { SOS_CALL_CHMOD, { C, 5, 0600 }, { 0600 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_OPENDIR, { C, 5 }, { 0 }, { { C, 5 } }, { 0 } },
        { SOS_CALL_READDIR, { 1, D, 9999 }, { 1, 4096 }, { { 0 } }, { D, 4096 } },
        { SOS_CALL_CLOSEDIR, { 1 }, { 1 }, { { 0 } }, { 0 } },
        { SOS_CALL_CONNECT, { C, 76 }, { 0 }, { { C, 76 } }, { 0 } },
        { SOS_CALL_SECRET_SEND, { C, 560 }, { 0 }, { { C, 560 } }, { 0 } },
        { SOS_CALL_START_TLS, { 64, 0, 0, 7 }, { 64 }, { { 0 } }, { 0 } },
        { SOS_CALL_CONN_INFO, { 64, D, 9999 }, { 64, 4096 }, { { 0 } }, { D, 4096 } },
        { SOS_CALL_POLL, { END - 64, 8, 500 }, { 500 }, { { END - 64, 64 } }, { END - 64, 64 } },
        { SOS_CALL_RANDOM, { D, 9999 }, { 4096 }, { { 0 } }, { D, 4096 } },
        { SOS_CALL_RANDOM_KEY, { D, 9999 }, { 4096 }, { { 0 } }, { D, 4096 } },
        { SOS_CALL_LOG, { C, 200 }, { 0 }, { { C, 200 } }, { 0 } },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        native_look_t l = native_look(&MEM, S[i].number, S[i].a);
        CHECK_EQ(l.what, NATIVE_ASK);
        CHECK_EQ(l.req.number, S[i].number);
        CHECK_EQ(l.req.arg[0], S[i].arg[0]);
        CHECK_EQ(l.req.arg[1], S[i].arg[1]);
        CHECK(l.req.arg[2] == S[i].arg[2] && l.req.arg[3] == S[i].arg[3]);
        CHECK_EQ(l.req.len, S[i].in[0][1] + S[i].in[1][1]);
        for (int k = 0; k < 2; k++) {
            CHECK_EQ(l.in[k].at, S[i].in[k][0]);
            CHECK_EQ(l.in[k].len, S[i].in[k][1]);
        }
        CHECK_EQ(l.out.at, S[i].out[0]);
        CHECK_EQ(l.out.len, S[i].out[1]);
    }
}

// A list to wait on is as long as its number says, and is written too.
TEST(a_list) {
    CHECK(answers(look(SOS_CALL_POLL, 0x11202000, 0, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_POLL, 0x11202000, SOS_POLL_MAX + 1, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_POLL, 0x11202000, 0x20000001, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_POLL, 0x11200000, 1, 0), -SOS_EFAULT));
    CHECK(answers(look(SOS_CALL_POLL, 0x11210000 - 15, 2, 0), -SOS_EFAULT));
    CHECK(answers(look(SOS_CALL_CONNECT, 0x11202000, SOS_IO_MAX + 1, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_START_TLS, 64, 1, 0), -SOS_EINVAL));      // kept for later
    CHECK(answers(look(SOS_CALL_START_TLS, 64, 0, 1), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_SECRET_SEND, 0x11202000, SOS_IO_MAX + 1, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_LOG, 0x11202000, 0, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_LOG, 0x11202000, SOS_LOG_TEXT + 1, 0), -SOS_EINVAL));
}

// Every span of every call: not its own, or not to be written.
TEST(asks_with_bad_spans) {
    enum { D = 0x11202000, C = 0x11200000 };
    static const struct { uint32_t at, len; bool readable; } BAD[] = {
        { 0, 5, false }, { 0x20000000, 5, false }, { 0x1120fffe, 5, false }, { 0x11200ffe, 5, false },
        { 0xfffffffe, 5, false }, { 0x11210000, 1, false }, { C, 5, true },
    };
    static const struct { uint32_t number; int at, len; bool writes; } SPAN[] = {
        { SOS_CALL_OPEN, 0, 1, false }, { SOS_CALL_STAT, 0, 1, false }, { SOS_CALL_STAT, 2, 3, true },
        { SOS_CALL_ACCESS, 0, 1, false }, { SOS_CALL_UNLINK, 0, 1, false }, { SOS_CALL_RENAME, 0, 1, false },
        { SOS_CALL_RENAME, 2, 3, false }, { SOS_CALL_MKDIR, 0, 1, false }, { SOS_CALL_RMDIR, 0, 1, false },
        { SOS_CALL_CHMOD, 0, 1, false }, { SOS_CALL_KEEP, 0, 1, false }, { SOS_CALL_TAKE_PERM, 0, 1, false }, { SOS_CALL_RENAME_AS, 0, 1, false },
        { SOS_CALL_RENAME_AS, 2, 3, false },
        { SOS_CALL_PROGRESS, 0, 1, false }, { SOS_CALL_OPENDIR, 0, 1, false }, { SOS_CALL_READ, 1, 2, true },
        { SOS_CALL_FSTAT, 1, 2, true }, { SOS_CALL_READDIR, 1, 2, true }, { SOS_CALL_WRITE, 1, 2, false },
        { SOS_CALL_LSEEK, 1, -1, true }, { SOS_CALL_GETCWD, 0, 1, true }, { SOS_CALL_TIME, 0, -1, true },
        { SOS_CALL_CLOCK, 0, -1, true }, { SOS_CALL_HEAP, 0, -1, true }, { SOS_CALL_SCREEN_OPEN, 0, 1, true },
        { SOS_CALL_SCREEN_DRAW, 0, 1, false }, { SOS_CALL_SCREEN_KEY, 0, 1, true },
        { SOS_CALL_CONNECT, 0, 1, false }, { SOS_CALL_SECRET_SEND, 0, 1, false }, { SOS_CALL_CONN_INFO, 1, 2, true }, { SOS_CALL_RANDOM, 0, 1, true },
        { SOS_CALL_RANDOM_KEY, 0, 1, true }, { SOS_CALL_LOG, 0, 1, false },
    };
    // The three whose numbers stand elsewhere.
    for (size_t k = 0; k < sizeof BAD / sizeof *BAD; k++) {
        native_look_t l = native_look(&MEM, SOS_CALL_SETATTR_IF, (uint32_t[4]){ D, 5, BAD[k].at, 28 });
        CHECK(BAD[k].readable ? l.what == NATIVE_ASK : answers(l, -SOS_EFAULT));
        l = native_look(&MEM, SOS_CALL_UNLINK_IF, (uint32_t[4]){ D, 5, BAD[k].at, 12 });
        CHECK(BAD[k].readable ? l.what == NATIVE_ASK : answers(l, -SOS_EFAULT));
        CHECK(answers(native_look(&MEM, SOS_CALL_MKDIR_STAT, (uint32_t[4]){ D, 5, 0700 | 48u << 16, BAD[k].at }), -SOS_EFAULT));
        if (BAD[k].readable)
            continue;
        CHECK(answers(native_look(&MEM, SOS_CALL_SETATTR_IF, (uint32_t[4]){ BAD[k].at, BAD[k].len, D, 28 }), -SOS_EFAULT));
        CHECK(answers(native_look(&MEM, SOS_CALL_UNLINK_IF, (uint32_t[4]){ BAD[k].at, BAD[k].len, D, 12 }), -SOS_EFAULT));
        CHECK(answers(native_look(&MEM, SOS_CALL_MKDIR_STAT, (uint32_t[4]){ BAD[k].at, BAD[k].len, 48u << 16, D }), -SOS_EFAULT));
    }
    CHECK(answers(native_look(&MEM, SOS_CALL_SETATTR_IF, (uint32_t[4]){ D, 5, D, 27 }), -SOS_EINVAL));
    CHECK(answers(native_look(&MEM, SOS_CALL_UNLINK_IF, (uint32_t[4]){ D, 5, D, 11 }), -SOS_EINVAL));
    CHECK(answers(native_look(&MEM, SOS_CALL_UNLINK_IF, (uint32_t[4]){ D, 5, D, 28 }), -SOS_EINVAL));
    CHECK(answers(native_look(&MEM, SOS_CALL_UNLINK_IF, (uint32_t[4]){ D, 5, D, 0xffffffff }), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_PROGRESS, D, SOS_PROGRESS_MAX + 1, 0), -SOS_EINVAL));
    for (size_t i = 0; i < sizeof SPAN / sizeof *SPAN; i++) {
        for (size_t k = 0; k < sizeof BAD / sizeof *BAD; k++) {
            uint32_t a[4] = { D, 5, D, 5 };
            if (SPAN[i].at == 1)
                a[0] = 3;
            a[SPAN[i].at] = BAD[k].at;
            if (SPAN[i].len >= 0)
                a[SPAN[i].len] = BAD[k].len;
            native_look_t l = native_look(&MEM, SPAN[i].number, a);
            if (BAD[k].readable && !SPAN[i].writes)
                CHECK_EQ(l.what, NATIVE_ASK);
            else
                CHECK(answers(l, -SOS_EFAULT));
        }
    }
    // Paths too long, whatever they point to: the request's data has room for two of the longest.
    static const uint32_t LONG[] = { SOS_PATH_LONG + 1, 5000, 0xffffffff };
    for (size_t k = 0; k < 3; k++) {
        CHECK(answers(look(SOS_CALL_OPEN, D, LONG[k], 0), -SOS_ENAMETOOLONG));
        CHECK(answers(native_look(&MEM, SOS_CALL_RENAME, (uint32_t[4]){ D, 5, D, LONG[k] }), -SOS_ENAMETOOLONG));
    }
}

TEST(its_own_calls) {
    native_look_t l = look(SOS_CALL_ISATTY, 0xffffffff, 0, 0);
    CHECK(l.what == NATIVE_TTY && l.value == -1);
    l = look(SOS_CALL_GETCWD, 0x11202000, 5000, 0);
    CHECK(l.what == NATIVE_ASK && l.req.arg[0] == SOS_IO_MAX && !l.req.len);
    CHECK(l.out.at == 0x11202000 && l.out.len == SOS_IO_MAX);
    l = look(SOS_CALL_TIME, 0x11202000, 0, 0);
    CHECK(l.what == NATIVE_ASK && l.out.at == 0x11202000 && l.out.len == 8 && !l.req.len);
    l = look(SOS_CALL_CLOCK, 0x1120fff8, 0, 0);
    CHECK(l.what == NATIVE_CLOCK && l.at == 0x1120fff8);
    CHECK(answers(look(SOS_CALL_CLOCK, 0x1120fff9, 0, 0), -SOS_EFAULT));
    l = look(SOS_CALL_HEAP, 0x1120fff8, 0, 0);
    CHECK(l.what == NATIVE_HEAP && l.at == 0x1120fff8 && !l.use);
    CHECK(!l.value && native_look(&MEM, SOS_CALL_HEAP, (uint32_t[4]){ 0x11202000, 0, 0, SOS_HEAP_ASKS }).value == 1);
    l = look(SOS_CALL_HEAP_TO, 0xfffffff0, 1, 2);
    CHECK(l.what == NATIVE_HEAP_TO && l.at == 0xfffffff0);      // checked where it is done
    l = look(SOS_CALL_OUTPUT_CUT, 0xffffffff, 1, 2);
    CHECK(l.what == NATIVE_SAYS_CUT && !l.value);
    l = look(SOS_CALL_HEAP, 0x11202000, 0x1120fff4, 12);
    CHECK(l.what == NATIVE_HEAP && l.at == 0x11202000 && l.use == 0x1120fff4);
    l = look(SOS_CALL_HEAP, 0x11202000, 0x11200000, 12);
    CHECK(l.what == NATIVE_HEAP && !l.use);     // in its code; the others are test_native_core1.c's
    CHECK(answers(look(SOS_CALL_HEAP, 0x1120fffc, 0, 0), -SOS_EFAULT));
    l = look(SOS_CALL_SCREEN_OPEN, 0x11202000, 4, 0);
    CHECK(l.what == NATIVE_ASK && l.req.arg[0] == 4 && l.out.at == 0x11202000 && l.out.len == 4 && !l.req.len);
    l = look(SOS_CALL_SCREEN_KEY, 0x11202000, 5000, 77);
    CHECK(l.what == NATIVE_ASK && l.req.arg[0] == SOS_IO_MAX && l.req.arg[1] == 77 && l.out.len == SOS_IO_MAX);
    l = look(SOS_CALL_SCREEN_DRAW, 0x11202000, SOS_SCREEN_DATA, 0);
    CHECK(l.what == NATIVE_ASK && l.req.len == SOS_SCREEN_DATA && l.in[0].at == 0x11202000 &&
          l.in[0].len == SOS_SCREEN_DATA && !l.out.len);
    CHECK(answers(look(SOS_CALL_SCREEN_DRAW, 0x11202000, SOS_SCREEN_DATA + 1, 0), -SOS_EINVAL));
    CHECK(answers(look(SOS_CALL_SCREEN_DRAW, 0x11202000, 0xffffffff, 0), -SOS_EFAULT));
    CHECK_EQ(look(SOS_CALL_SCREEN_CLOSE, 0, 0, 0).what, NATIVE_ASK);
    l = look(SOS_CALL_SLEEP, 7, 2, 0);
    CHECK(l.what == NATIVE_SLEEP && l.us == (2ull << 32 | 7));
}

TEST(exits) {
    static const struct { uint32_t given; int32_t status; } S[] = {
        { 0, 0 }, { 1, 1 }, { 255, 255 }, { 256, 0 }, { 0xffffffff, 255 },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        native_look_t l = look(SOS_CALL_EXIT, S[i].given, 0, 0);
        CHECK_EQ(l.what, NATIVE_EXIT);
        CHECK_EQ(l.value, S[i].status);
    }
}

TEST(writes) {
    static const struct { uint32_t file, at, len; int32_t error; uint32_t prints; } S[] = {
        { 1, 0x11202000, 5, 0, 5 }, { 2, 0x11202000, 5, 0, 5 },
        { 1, 0x11200000, 0x1000, 0, 4096 },             // constants in the code, to its last byte
        { 1, 0x11202000, 4096, 0, 4096 }, { 1, 0x11202000, 4097, 0, 4096 }, { 1, 0x11202000, 0xe000, 0, 4096 },
        { 1, 0x1120ffff, 1, 0, 1 },
        // Not its own, though the first 4 KB of some would be.
        { 1, 0x11202000, 0xe001, -SOS_EFAULT, 0 }, { 1, 0x11202000, 0xffffffff, -SOS_EFAULT, 0 },
        { 1, 0x1120ffff, 2, -SOS_EFAULT, 0 }, { 1, 0x11210000, 1, -SOS_EFAULT, 0 },
        { 1, 0x11201fff, 2, -SOS_EFAULT, 0 }, { 1, 0x11200fff, 2, -SOS_EFAULT, 0 },
        { 1, 0x111fffff, 1, -SOS_EFAULT, 0 }, { 1, 0, 4, -SOS_EFAULT, 0 }, { 1, 0x20000000, 4, -SOS_EFAULT, 0 },
        { 1, 0xfffffffe, 4, -SOS_EFAULT, 0 }, { 1, 0x10000000, 4, -SOS_EFAULT, 0 },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        native_look_t l = look(SOS_CALL_WRITE, S[i].file, S[i].at, S[i].len);
        if (S[i].error) {
            CHECK(answers(l, S[i].error));
            continue;
        }
        CHECK_EQ(l.what, NATIVE_PRINT);
        CHECK_EQ(l.at, S[i].at);
        CHECK_EQ(l.len, S[i].prints);
    }
    CHECK(answers(look(SOS_CALL_WRITE, 1, 0, 0), 0));   // nothing, from anywhere
}

#define AT 0x1120e000u

static uint32_t word(const uint8_t *p, uint32_t at) {
    uint32_t v;
    memcpy(&v, p + at, 4);
    return v;
}

TEST(arguments) {
    static char prog[] = "prog", none[] = "", ab[] = "a b", user[] = "USER=ann", pwd[] = "PWD=/";
    static char *const argv[] = { prog, none, ab }, *const env[] = { user, pwd };
    _Alignas(8) uint8_t out[128];
    memset(out, 0xee, sizeof out);
    uint32_t n = native_args(NULL, 0, 3, argv, 2, env);
    CHECK_EQ(n % 8, 0);
    CHECK_EQ(native_args(out, AT, 3, argv, 2, env), n);
    for (uint32_t i = 0; i < 3; i++)
        CHECK(!strcmp((char *)out + (word(out, 4 * i) - AT), argv[i]));
    CHECK_EQ(word(out, 12), 0);
    for (uint32_t i = 0; i < 2; i++)
        CHECK(!strcmp((char *)out + (word(out, 16 + 4 * i) - AT), env[i]));
    CHECK_EQ(word(out, 24), 0);
    CHECK_EQ(out[n], 0xee);
    // None at all: the two NULLs.
    CHECK_EQ(native_args(out, AT, 0, NULL, 0, NULL), 8);
    CHECK_EQ(word(out, 0) | word(out, 4), 0);
}

TEST(arguments_that_do_not_fit) {
    static char x[] = "x", big[NATIVE_ARGS_MAX + 1], *argv[NATIVE_WORDS + 1];
    static uint8_t out[NATIVE_ARGS_MAX + 8];
    memset(big, 'x', sizeof big - 1);
    argv[0] = big;
    // One argument: its pointer, two NULLs and the string.
    big[NATIVE_ARGS_MAX - 12 - 1] = '\0';
    out[NATIVE_ARGS_MAX] = 0xee;
    CHECK_EQ(native_args(out, AT, 1, argv, 0, NULL), NATIVE_ARGS_MAX);
    CHECK_EQ(out[NATIVE_ARGS_MAX], 0xee);
    CHECK_EQ(out[NATIVE_ARGS_MAX - 1], 0);
    big[NATIVE_ARGS_MAX - 12 - 1] = 'x';
    big[NATIVE_ARGS_MAX - 12] = '\0';
    CHECK_EQ(native_args(NULL, AT, 1, argv, 0, NULL), 0);
    CHECK_EQ(native_args(out, AT, 1, argv, 0, NULL), 0);
    CHECK_EQ(out[NATIVE_ARGS_MAX], 0xee);
    for (int i = 0; i <= NATIVE_WORDS; i++)
        argv[i] = x;
    CHECK(native_args(NULL, AT, NATIVE_WORDS, argv, 0, NULL) != 0);
    CHECK_EQ(native_args(NULL, AT, NATIVE_WORDS + 1, argv, 0, NULL), 0);
    CHECK_EQ(native_args(NULL, AT, 0, NULL, NATIVE_WORDS + 1, argv), 0);
    CHECK_EQ(native_args(NULL, AT, -1, argv, 0, NULL), 0);
}

// The figures: 4 KB of code, 1000 bytes of variables, a heap of 10000, a stack of 4096, 96 bytes of arguments.
// What a refused wish would have taken: the address may be any number.
TEST(what_was_refused) {
    for (int apart = 0; apart < 2; apart++) {
        load_t l = { .apart = apart, .heap = 0x11020000, .stack_low = 0x11100000, .stack_top = 0x11108000 };
        l.mem.code = (core1_span_t){ apart ? 0x11700000 : 0x11000000, apart ? 0x11710000 : 0x11010000 };
        l.mem.data = (core1_span_t){ 0x11010000, 0x11109000 };
        const uint32_t has = apart ? 0xf9000 : 0x109000, most = 8u << 20;
        CHECK_EQ(native_arena(&l), has);
        static const uint32_t none[] = { 0, 1, 0x11020000, 0x110fffff, 0x11100000 };
        for (unsigned i = 0; i < sizeof none / sizeof *none; i++)
            CHECK_EQ(native_needed(&l, none[i]), 0);
        CHECK_EQ(native_needed(&l, 0x11100001), has + 1);
        CHECK_EQ(native_needed(&l, 0x11100000 + (most - has)), most);
        CHECK_EQ(native_needed(&l, 0x11100001 + (most - has)), NATIVE_TOO_MUCH);
        CHECK_EQ(native_needed(&l, 0xffffffff), NATIVE_TOO_MUCH);
        l.mem.data.end = 0x11000000 + most + (apart ? 0x10000 : 0);     // all that there is: nothing more is possible
        CHECK_EQ(native_needed(&l, 0x11100001), NATIVE_TOO_MUCH);
    }
}

TEST(what_is_used) {
    enum { CODE = 0x11200000, DATA = CODE + 4096, HEAP = DATA + 1000, LOW = HEAP + 10000, TOP = LOW + 4096, END = TOP + 96, REST = 4096 + 1000 + 96 };
    const uint32_t NONE = 0xffffffff;
    load_t l = { .heap = HEAP, .stack_low = LOW, .stack_top = TOP, .mem = { .code = { CODE, DATA }, .data = { DATA, END } } };
    static const struct { sos_use_t says; uint32_t stack, now, most, heap, blocks, deep; } S[] = {
        { { 100, 300, HEAP + 400 }, 50, 100 + 50, 400 + 50, 400, 300, 50 },
        { { 0, 300, HEAP + 400 }, 0, 0, 400, 400, 300, 0 },             // all given back
        { { 0, 0, HEAP + 400 }, 50, 450, 450, 400, 0, 50 },             // a malloc() of its own: sbrk() alone is known
        { { 0, 0, HEAP }, 4096, 4096, 4096, 0, 0, 4096 },
        { { 100, 300, LOW }, 50, 150, 10050, 10000, 300, 50 },
        // What can't be, and words of different moments.
        { { 500, 300, HEAP + 400 }, 50, 350, 450, 400, 300, 50 },
        { { 100, 600, HEAP + 400 }, 50, 150, 450, 400, 400, 50 },
        { { NONE, 300, HEAP + 400 }, 50, 350, 450, 400, 300, 50 },
        { { 100, NONE, HEAP + 400 }, 50, 150, 450, 400, 400, 50 },
        { { 100, 300, NONE }, 50, 150, 10050, 10000, 300, 50 },
        { { NONE, NONE, NONE }, NONE, 14096, 14096, 10000, 10000, 4096 },
        { { 100, 300, HEAP - 1 }, 50, 50, 50, 0, 0, 50 },
        { { 100, 300, 1 }, 50, 50, 50, 0, 0, 50 },
    };
    for (int apart = 0; apart < 3; apart++) {   // its code in its arena; beside it and shared; beside it and its own
        l.apart = apart != 0;
        uint32_t code = apart == 2 ? 4096 : 0, rest = apart == 1 ? REST - 4096 : REST;
        for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
            native_used_t u = native_used(&l, code, &S[i].says, S[i].stack);
            CHECK(u.known && u.given == rest + 14096 && u.now == rest + S[i].now && u.most == rest + S[i].most);
            CHECK(u.heap == S[i].heap && u.blocks == S[i].blocks && u.stack == S[i].deep && u.now <= u.most && u.most <= u.given);
        }
        native_used_t u = native_used(&l, code, &(sos_use_t){ 100, 300, 0 }, 50);
        CHECK(!u.known && u.given == rest + 14096 && !u.now && !u.most);
    }
}

TEST_MAIN(
    RUN(what_was_refused);
    RUN(what_is_used);
    RUN(numbers);
    RUN(nothing_in_the_gap);
    RUN(asks);
    RUN(a_list);
    RUN(asks_with_bad_spans);
    RUN(its_own_calls);
    RUN(exits);
    RUN(writes);
    RUN(arguments);
    RUN(arguments_that_do_not_fit);
)
