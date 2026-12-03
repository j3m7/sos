// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Keeps libgcc's ARM exception unwinder out of the image (issue #788).
//
// newlib's setjmp.o (which Lua's ldo.c brings in) carries an .ARM.exidx entry, and that entry
// names the personality routine __aeabi_unwind_cpp_pr0. Left to libgcc, that one reference
// links the whole unwinder (unwind-arm.o, pr-support.o, libunwind.o): 3.3 KB that the Pico
// SDK's linker script places in RAM, plus the same again in flash for its load image.
//
// Nothing here can unwind. The firmware is C built without -fexceptions, and Lua's errors use
// setjmp/longjmp. These definitions satisfy the references so libgcc's never link. Code that
// really throws (C++, or C with -fexceptions) would need libgcc's unwinder for its other entry
// points, and unwind-arm.o defines these routines too, so such a build stops at the link with a
// duplicate symbol before it could ever call one of these. If one is called all the same, it
// panics: a fault record and a reset, reported at the next boot, rather than a silent return
// into code that expects an unwind.

#include "core/fault.h"

void __aeabi_unwind_cpp_pr0(void) __attribute__((noreturn));
void __aeabi_unwind_cpp_pr1(void) __attribute__((noreturn));
void __aeabi_unwind_cpp_pr2(void) __attribute__((noreturn));

void __aeabi_unwind_cpp_pr0(void) {
    sos_panic("exception unwinder called (pr0); the image is built without one");
}

void __aeabi_unwind_cpp_pr1(void) {
    sos_panic("exception unwinder called (pr1); the image is built without one");
}

void __aeabi_unwind_cpp_pr2(void) {
    sos_panic("exception unwinder called (pr2); the image is built without one");
}
