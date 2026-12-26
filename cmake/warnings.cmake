# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Compiler warnings for SOS's own sources, shared by the firmware (CMakeLists.txt) and the host
# tests (tests/CMakeLists.txt), so both builds check the same code the same way. Third-party
# sources (Lua, wolfSSL, wolfSSH, the SD card driver) don't get them. The copied pico-sshd files
# do (firmware only; CMakeLists.txt): SOS changed them too much to leave them out.
#
# Beyond -Wall -Wextra, the ones chosen are those that point at bugs, not style:
#   -Wconversion -Wsign-conversion  silent truncation and sign changes. On the 32-bit target
#                                   int, long and size_t are all 32 bits; the 64-bit host build
#                                   catches size_t -> int truncation the firmware build can't.
#   -Wshadow                        a declaration hiding another (a loop's n hiding a parameter n)
#   -Wformat=2                      printf formats that aren't literals, and %n
#   -Wcast-qual -Wwrite-strings     const dropped by a cast, or string literals written through
#   -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition
#                                   f() taking anything, and external functions without a
#                                   declaration in a header (should be static, or declared)
#   -Wredundant-decls               the same function declared twice
#   -Wundef                         #if on an undefined macro (a misspelled config switch is 0)
#   -Wvla                           variable-length arrays: unbounded stack use
#   -Wdouble-promotion              float arithmetic done in double; the Cortex-M33 FPU is
#                                   single precision, so double is software emulation
#   -Wcast-align=strict             casts to more aligned types, whatever the target allows
#   -Wtrampolines                  code put on the stack for a nested function (GCC): the stack is
#                                   never to be run (docs/design/core0-mpu.md)
#   -Wnull-dereference -Wduplicated-cond -Wlogical-op -Wpointer-arith
#
# Left out: -Wformat-truncation=2 (assumes any caller-given size could be 1; level 1 is in
# -Wall), -Wswitch-default (style; a default hides -Wswitch's missing-enum warning) and
# -Wjump-misses-init (C++ compatibility; flags the usual goto-cleanup pattern).
set(SOS_WARNINGS
    -Wall -Wextra
    -Wconversion -Wsign-conversion
    -Wshadow
    -Wformat=2
    -Wcast-qual -Wwrite-strings
    -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition
    -Wredundant-decls
    -Wundef
    -Wvla
    -Wdouble-promotion
    -Wnull-dereference -Wpointer-arith
)
# GCC's own (the firmware's compiler). The host tests also build with clang (CC=clang), which
# has no -Wduplicated-cond, -Wlogical-op or -Wtrampolines, and whose -Wcast-align is what =strict is in GCC.
if (CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND SOS_WARNINGS -Wcast-align=strict -Wduplicated-cond -Wlogical-op
         -Wtrampolines)
else()
    list(APPEND SOS_WARNINGS -Wcast-align)
endif()
