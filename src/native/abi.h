// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The calls of a native program (docs/design/native.md §5, §12): their numbers, flags, errors and
// structures. Programs on the card outlive a firmware update: a number is never used again for
// something else, and a structure only grows at its end. The calls on files, which scripts can use too,
// are in files/openfiles_abi.h. No other SOS header is needed, since the programs' own library has a copy
// of the two.

#ifndef SOS_ABI_H
#define SOS_ABI_H

#include "files/openfiles_abi.h"

#define SOS_ABI_VERSION 1

// `svc 0` with the number in r12 and the words in r0 to r3; the answer in r0, below 0 an error's
// number negated. "path" is an address and a length without a zero byte's.
enum {
    // 0 to 29: the calls on files and directories (files/openfiles_abi.h).
    // The program itself.
    SOS_CALL_EXIT = 30,                 // status: its low 8 bits. Doesn't return
};

#endif
