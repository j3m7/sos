// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The update slots on a flash of 4 MB (docs/design/ota.md §3): the Pico 2 W built with SOS_OTA. As
// slots_16mb.h; the partition table is tools/slots-4mb.json. Slot A starts right after the partition
// table's two places. One sector is left between `update`'s three and the lowest store.

#define SLOT_SIZE     0x1f8000u
#define SLOT_A_OFFSET 0x002000u
#define SLOT_B_OFFSET 0x1fa000u
#define UPDRUN_FIRST_OFFSET  0x3f2000u
#define UPDRUN_FLAG_OFFSET   0x3f3000u
#define UPDRUN_RECORD_OFFSET 0x3f4000u
