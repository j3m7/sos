// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A failed assert(), written without stdio: musl's would bring printf() into every program that has one, and this one
// still speaks when a stream or the heap is what is broken.

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void say(const char *s) {
    if (write(2, s, strlen(s)) < 0)
        return;
}

_Noreturn void __assert_fail(const char *what, const char *file, int line, const char *function) {
    char number[12], *at = number + sizeof number;
    *--at = '\0';
    do
        *--at = (char)('0' + line % 10);
    while ((line /= 10) > 0);
    say("Assertion failed: ");
    say(what);
    say(" (");
    say(file);
    say(": ");
    say(function ? function : "");
    say(": ");
    say(at);
    say(")\n");
    abort();
}
