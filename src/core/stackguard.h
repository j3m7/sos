// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Stack canaries (issue #295; docs/security/design.md, "Stack canaries"). The firmware is built
// with -fstack-protector-strong: each function with a local array, or a local whose address is
// taken, keeps a copy of __stack_chk_guard between its locals and its saved registers, and checks
// it before returning. An overrun that reaches the return address has overwritten the copy on the
// way, and the check calls __stack_chk_fail() instead of returning.
//
// This file defines the guard and seeds it from the RP2350's TRNG during the SDK's runtime
// initialisation, before main() and before any protected function runs. The guard newlib would
// otherwise bring is a constant (0xff0a0000) on bare metal. __stack_chk_fail() is in fault.c:
// it leaves a fault record and resets, and the next boot reports "stack smashing detected".
//
// stackguard.c is compiled without -fstack-protector (CMakeLists.txt): it runs while the guard
// changes, so a frame of its own would hold the old value and fail its check on return.

#ifndef SOS_STACKGUARD_H
#define SOS_STACKGUARD_H

#include <stdbool.h>
#include <stdint.h>

// The guard the compiler's checks compare against. Its lowest byte is always 0 (a terminator
// canary: a string copy can't write it, and a string read stops at it), the other 24 bits come
// from the TRNG.
extern uintptr_t __stack_chk_guard;

// Called by a protected function whose copy of the guard was overwritten (fault.c). Never
// returns: records the cause and resets the chip.
void __stack_chk_fail(void) __attribute__((noreturn));

// False if the TRNG gave no usable bits at boot and the guard came from the fallback (the ring
// oscillator's random bit and the timer): main() logs it.
bool stackguard_from_trng(void);

#endif
