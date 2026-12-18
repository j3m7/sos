// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Minimal test harness for host-side unit tests: no dependencies, one executable per suite.
//
//   TEST(name) { CHECK(cond); CHECK_EQ(actual, expected); }
//   TEST_MAIN(RUN(name); RUN(other);)
//
// A suite runs every RUN() with no arguments. With arguments it runs only the named tests, and
// with --except first, all but those: tests/CMakeLists.txt can split a slow suite into several
// ctest cases this way, so that `ctest -j` runs them side by side. Code in TEST_MAIN outside a
// RUN() (setup) runs every time. A name no RUN() has fails the suite, so a renamed test can't
// drop out of a split unseen. A suite with its own main() does the same with test_args() first
// and test_unknown_names() last.

#ifndef SOS_TEST_H
#define SOS_TEST_H

#include <stdio.h>
#include <string.h>

static int test_checks, test_failures;
static const char *test_current = "(before any test)";
static int test_argc, test_except;
static char **test_argv;
static unsigned char test_named[64];     // argv[i] matched a RUN()

static inline int test_selected(const char *name) {
    if (test_argc <= 1)
        return 1;
    for (int i = 1 + test_except; i < test_argc; i++) {
        if (!strcmp(test_argv[i], name)) {
            test_named[i] = 1;
            return !test_except;
        }
    }
    return test_except;
}

// The names a run asks for (main's argc and argv): 0, or 2 for more than test_named[] holds.
static inline int test_args(int argc, char **argv) {
    if (argc > (int)sizeof(test_named)) {
        fprintf(stderr, "%s: too many test names\n", argv[0]);
        return 2;
    }
    test_argc = argc;
    test_argv = argv;
    test_except = argc > 1 && !strcmp(argv[1], "--except");
    return 0;
}

static inline int test_unknown_names(void) {
    int unknown = 0;
    for (int i = 1 + test_except; i < test_argc; i++) {
        if (!test_named[i]) {
            fprintf(stderr, "no test named %s\n", test_argv[i]);
            unknown++;
        }
    }
    return unknown;
}

#define TEST(name) static void name(void)

#define CHECK(cond) do {                                                                    \
        test_checks++;                                                                      \
        if (!(cond)) {                                                                      \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK(%s) failed\n",                                \
                    __FILE__, __LINE__, test_current, #cond);                               \
        }                                                                                   \
    } while (0)

#define CHECK_EQ(actual, expected) do {                                                     \
        long long a_ = (long long)(actual), e_ = (long long)(expected);                     \
        test_checks++;                                                                      \
        if (a_ != e_) {                                                                     \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: %s == %lld, expected %s == %lld\n",                 \
                    __FILE__, __LINE__, test_current, #actual, a_, #expected, e_);          \
        }                                                                                   \
    } while (0)

#define CHECK_MEM(actual, expected, len) do {                                               \
        test_checks++;                                                                      \
        if (memcmp((actual), (expected), (len)) != 0) {                                     \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: memory of %s differs from %s (%zu bytes)\n",        \
                    __FILE__, __LINE__, test_current, #actual, #expected, (size_t)(len));   \
        }                                                                                   \
    } while (0)

#define RUN(name) do {                                                                      \
        if (test_selected(#name)) {                                                         \
            test_current = #name;                                                           \
            name();                                                                         \
        }                                                                                   \
    } while (0)

#define TEST_MAIN(...)                                                                      \
    int main(int argc, char **argv) {                                                       \
        if (test_args(argc, argv))                                                          \
            return 2;                                                                       \
        __VA_ARGS__                                                                         \
        if (test_unknown_names())                                                           \
            return 2;                                                                       \
        printf("%d checks, %d failed\n", test_checks, test_failures);                       \
        return test_failures ? 1 : 0;                                                       \
    }

#endif
