// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a program's own start (start.c, in each program) gives the library (sos.c) once, before anything else of it is used.
#ifndef SOS_LIBC_START_H
#define SOS_LIBC_START_H

struct __sos_start {
    unsigned bytes;                 // sizeof this, as the program was built: later ones may be longer, and only grow at the end
    int (*main)(int argc, char **argv, char **envp);
    int argc;
    char **argv, **envp;
    unsigned has;                   // what the processor has (native/abi.h)
    void (*begin)(int argc, char **argv, char **envp);      // runs the program's constructors
    void (*end)(void);              // and its destructors: those that haven't run
};

// Runs the program, and ends it with what main() returns.
#ifdef __SOS_SHARED__
__attribute__((visibility("default")))
#endif
__attribute__((noreturn)) void __sos_start(const struct __sos_start *);

#endif
