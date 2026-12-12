// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The name the SD card library refers to in a part of it that SOS doesn't build
// (CMakeLists.txt lists the sources): its crash handler. The library's header is included so the
// compiler checks this against its declaration.

#include "pico/stdlib.h"

#include "crash.h"

// The library's assertions end here (its my_assert_func() calls this after printing). Its own
// version saved the details for a crash report of its own and reset. SOS has one way to stop:
// panic(), which src/core/fault.c records, so the next boot's log says where it came from.
void __attribute__((noreturn)) capture_assert(const char *file, int line, const char *func,
                                              const char *pred) {
    (void)file;
    (void)line;
    (void)func;
    (void)pred;
    panic("SD card library assertion failed");
}
