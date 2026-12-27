// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See slot.h: the running image's slot, from the QMI.

#include "core/slot.h"

#include "hardware/flash.h"
#include "hardware/structs/qmi.h"
#include "pico/stdlib.h"

#include "core/flashlayout.h"

#if SOS_HAVE_SLOTS
_Static_assert(SLOT_B_OFFSET + SLOT_SIZE <= UPDRUN_FIRST_OFFSET &&
               UPDRUN_RECORD_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_LOWEST_OFFSET, "slots below the stores");
#endif
_Static_assert(QMI_ATRANS0_BASE_BITS == 0xfffu && QMI_ATRANS0_SIZE_BITS == 0x7ffu << 16,
               "ATRANS0's fields, as slot.c reads them");

slot_id_t slot_running(void) {
    return slot_of(qmi_hw->atrans[0]);
}

const uint8_t *slot_running_image(uintptr_t alias, size_t *len) {
    extern char __flash_binary_start, __flash_binary_end;
    uintptr_t start = (uintptr_t)&__flash_binary_start, end = (uintptr_t)&__flash_binary_end;
    size_t at = start - XIP_BASE, n = (size_t)(end - start) + 4096;
    size_t left = slot_readable(qmi_hw->atrans[0], PICO_FLASH_SIZE_BYTES) - at;
    *len = n < left ? n : left;
    return (const uint8_t *)(alias + at);
}

#if SOS_HAVE_SLOTS
#if SOS_CARRIER_ADALOGGER
#define CARRIER "adalogger"
#else
#define CARRIER "none"
#endif
#ifdef SOS_UPDATE_INSTALL
#define LEVEL "1"
#else
#define LEVEL "0"                       // no SD card, so no `update install` and no trial
#endif
static const char record[] = "SOS-UPDATE=" PICO_BOARD "/" CARRIER "/" LEVEL;

const char *slot_update_record(void) { return record; }
#else
const char *slot_update_record(void) { return NULL; }
#endif

const uint8_t *slot_bytes(slot_id_t slot) {
    return flashlayout_ptr(slot == SLOT_B ? SLOT_B_OFFSET : SLOT_A_OFFSET);
}
