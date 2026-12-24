// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See slot.h: the running image's slot, from the QMI.

#include "core/slot.h"

#include "hardware/flash.h"
#include "hardware/structs/qmi.h"
#include "pico/stdlib.h"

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
