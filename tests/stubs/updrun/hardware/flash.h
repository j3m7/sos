// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdint.h>
#define FLASH_PAGE_SIZE 256u
#define FLASH_SECTOR_SIZE 4096u
#if defined(SOS_SLOTS_4MB) && SOS_SLOTS_4MB
#define PICO_FLASH_SIZE_BYTES 0x400000u
#else
#define PICO_FLASH_SIZE_BYTES 0x1000000u
#endif
extern uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
// Not XIP_BASE: nothing here may read through it.
#ifdef FAKE_XIP_BASE
#define XIP_BASE FAKE_XIP_BASE
#else
#define XIP_BASE ((uintptr_t)1 << 40)
#endif
#define XIP_NOCACHE_NOALLOC_BASE ((uintptr_t)1 << 41)
#define XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE ((uintptr_t)fake_flash)
void flash_start_xip(void);
void flash_range_erase(uint32_t offset, size_t len);
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len);
