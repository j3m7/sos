// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The system's OpenSSL in a MemorySanitizer build (SOS_TEST_MSAN). It isn't instrumented, so whatever it writes looks
// uninitialized: when it hands such bytes to strcmp() or the like, whose arguments MSan checks, and when a test reads
// what it was given. So those checks are off while OpenSSL runs, and what it gives is said to be set. The code under
// test stays checked. Nothing in any other build.

#pragma once

#if defined(__has_feature)
#if __has_feature(memory_sanitizer)
#define MSAN_HERE 1
#endif
#endif

#ifdef MSAN_HERE
#include <sanitizer/msan_interface.h>
#define OPENSSL_BEGINS() __msan_scoped_disable_interceptor_checks()
#define OPENSSL_ENDS() __msan_scoped_enable_interceptor_checks()
#define OPENSSL_GAVE(p, len) __msan_unpoison(p, len)
static inline void openssl_ends(const int *unused) { (void)unused; OPENSSL_ENDS(); }
// From here to the end of the block it is OpenSSL that runs.
#define OPENSSL_BLOCK() __attribute__((cleanup(openssl_ends), unused)) const int openssl_block = (OPENSSL_BEGINS(), 0)
#else
#define OPENSSL_BEGINS() ((void)0)
#define OPENSSL_ENDS() ((void)0)
#define OPENSSL_GAVE(p, len) ((void)0)
#define OPENSSL_BLOCK() ((void)0)
#endif
