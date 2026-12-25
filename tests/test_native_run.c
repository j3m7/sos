// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/run_call.c: what a native program's call asks for, with addresses that aren't its own among
// them, and how its arguments lie in its memory (docs/design/native.md §12.2, §12.4).

#include <stdint.h>
#include <string.h>

#include "native/run.h"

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
    static const uint32_t UNKNOWN[] = { 0, 1, 2, 3, 5, 13, 20, 29, 31, 100, 0x7fffffff, 0xffffffff };
    for (size_t i = 0; i < sizeof UNKNOWN / sizeof *UNKNOWN; i++)
        CHECK(answers(look(UNKNOWN[i], 1, 0x11202000, 4), -SOS_ENOSYS));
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
        { 0, 0x11202000, 5, -SOS_EBADF, 0 }, { 3, 0x11202000, 5, -SOS_EBADF, 0 },
        { 0xffffffff, 0x11202000, 5, -SOS_EBADF, 0 }, { 0x101, 0x11202000, 5, -SOS_EBADF, 0 },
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

TEST_MAIN(
    RUN(numbers);
    RUN(exits);
    RUN(writes);
    RUN(arguments);
    RUN(arguments_that_do_not_fit);
)
