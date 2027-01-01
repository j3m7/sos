// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a shared library says about itself (docs/design/shared-code.md): as note.c, and the SHA-256 of its whole file, made with zeros in
// that place. sdk/tools/lib-hash.py puts it in; SOS refuses a library whose hash is another, as it is damaged.

#include "native/abi.h"

__attribute__((section(".note.sos"), used, aligned(4)))
static const struct {
    unsigned name_len, len, type;
    char name[4];
    unsigned calls, heap, finds;
    unsigned char hash[32];
} note = { 4, 44, 1, "SOS", SOS_ABI_VERSION, 0, 0, { 0 } };
