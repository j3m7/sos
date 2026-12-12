// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See bounce.h.

#include "files/bounce.h"

#include <stdint.h>
#include <string.h>

#include "core/heaptag.h"

// Out of line, so only a read into the pool puts the chunk on the stack (core 0's is 8 KB).
static __attribute__((noinline)) FRESULT read_chunked(FIL *fp, uint8_t *dst, UINT btr, UINT *br) {
    _Alignas(4) uint8_t chunk[BOUNCE_CHUNK];    // word-aligned, as SDIO's DMA prefers
    while (*br < btr) {
        UINT want = btr - *br < sizeof(chunk) ? btr - *br : (UINT)sizeof(chunk);
        UINT got = 0;
        FRESULT fr = f_read(fp, chunk, want, &got);
        memcpy(dst + *br, chunk, got);          // what an error left read too: the file is past it
        *br += got;
        if (fr != FR_OK)
            return fr;
        if (got < want)
            break;                              // the file's end
    }
    return FR_OK;
}

FRESULT bounce_read(FIL *fp, void *dst, UINT btr, UINT *br) {
    if (heap_pool_of(dst) != HEAP_POOL_PSRAM)
        return f_read(fp, dst, btr, br);
    *br = 0;
    return read_chunked(fp, dst, btr, br);
}
