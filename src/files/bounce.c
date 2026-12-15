// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Card sectors through an SRAM buffer (files/bounce.h).

#include "files/bounce.h"

#include <string.h>

bool bounce_read(uint8_t *dst, uint32_t sector, uint32_t count, uint8_t *sram,
                 uint32_t sram_sectors, bounce_read_t read, void *ctx) {
    if (!sram_sectors)
        return false;
    while (count) {
        uint32_t n = count < sram_sectors ? count : sram_sectors;
        if (!read(ctx, sram, sector, n))
            return false;
        memcpy(dst, sram, (size_t)n * BOUNCE_SECTOR);
        dst += (size_t)n * BOUNCE_SECTOR;
        sector += n;
        count -= n;
    }
    return true;
}

bool bounce_write(const uint8_t *src, uint32_t sector, uint32_t count, uint8_t *sram,
                  uint32_t sram_sectors, bounce_write_t write, void *ctx) {
    if (!sram_sectors)
        return false;
    while (count) {
        uint32_t n = count < sram_sectors ? count : sram_sectors;
        memcpy(sram, src, (size_t)n * BOUNCE_SECTOR);
        if (!write(ctx, sram, sector, n))
            return false;
        src += (size_t)n * BOUNCE_SECTOR;
        sector += n;
        count -= n;
    }
    return true;
}
