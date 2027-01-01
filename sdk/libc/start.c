// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The beginning of a program that uses the C library: what has to be in the program's own file, also when the library isn't.

#include "start.h"

int main(int argc, char **argv, char **envp);

#ifdef SOS_ELF
// Constructors and destructors (C has none, but __attribute__((constructor)) makes them): the linker's lists of
// them, in their order.
typedef void start_fn(int argc, char **argv, char **envp);
extern start_fn *__preinit_array_start[], *__preinit_array_end[], *__init_array_start[], *__init_array_end[];
extern void (*__fini_array_start[])(void), (*__fini_array_end[])(void);
static unsigned to_end;                     // destructors that haven't run: none twice, if one calls exit()

static void begin_all(int argc, char **argv, char **envp) {
    to_end = (unsigned)(__fini_array_end - __fini_array_start);
    for (unsigned i = 0; i < (unsigned)(__preinit_array_end - __preinit_array_start); i++)
        __preinit_array_start[i](argc, argv, envp);
    for (unsigned i = 0; i < (unsigned)(__init_array_end - __init_array_start); i++)
        __init_array_start[i](argc, argv, envp);
}

static void end_all(void) {
    while (to_end)
        __fini_array_start[--to_end]();
}
#else
static void begin_all(int argc, char **argv, char **envp) { (void)argc, (void)argv, (void)envp; }
static void end_all(void) {}
#endif

#ifdef SOS_ELF
// In the compiler's run time library, for the routines that compute doubles: only in programs that have those.
extern void __thumb_has(unsigned what) __attribute__((weak));
#endif

void _start(int argc, char **argv, char **envp, unsigned has) {
#ifdef SOS_ELF
    if (__thumb_has)
        __thumb_has(has);
#else
    (void)has;
#endif
    const struct __sos_start program = { sizeof program, main, argc, argv, envp, has, begin_all, end_all };
    __sos_start(&program);
}
