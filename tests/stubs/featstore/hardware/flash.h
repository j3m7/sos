// Host-test stand-in for the Pico SDK header: the flash is an array of the test's
// (tests/test_featstore.c), just large enough for the stores at its end.
#pragma once
#include <stddef.h>
#include <stdint.h>
#define FLASH_PAGE_SIZE 256u
#define FLASH_SECTOR_SIZE 4096u
#define PICO_FLASH_SIZE_BYTES (9u * FLASH_SECTOR_SIZE)
extern uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
// Flash's windows. The stores are read through the untranslated one only; the two others have
// something else in them, as they do for an image started from an update slot.
extern uint8_t fake_slot[PICO_FLASH_SIZE_BYTES], fake_slot_nocache[PICO_FLASH_SIZE_BYTES];
#define XIP_BASE ((uintptr_t)fake_slot)
#define XIP_NOCACHE_NOALLOC_BASE ((uintptr_t)fake_slot_nocache)
#define XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE ((uintptr_t)fake_flash)
void flash_range_erase(uint32_t offset, size_t len);
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len);
