// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The update slots on a flash of 16 MB (docs/design/ota.md §3): the Pico Plus 2 W. Only plain
// numbers here: cmake/image-fits.cmake and tests/slots_test.cmake read them. tools/slots.json is the
// partition table, and tools/flash.sh knows the offsets too.

#define SLOT_SIZE     0x400000u
#define SLOT_A_OFFSET 0x010000u
#define SLOT_B_OFFSET 0x410000u
// Beside the slots (core/updrun.h), a sector each.
#define UPDRUN_FIRST_OFFSET  0x810000u
#define UPDRUN_FLAG_OFFSET   0x811000u
#define UPDRUN_RECORD_OFFSET 0x812000u
