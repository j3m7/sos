// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The parts of tools/host/sdcrypt.c that tests/test_sdcrypt.c calls (built with
// SDCRYPT_TOOL_NO_MAIN), to cross-check src/files/sdcrypt.c against OpenSSL.

#ifndef SOS_SDCRYPT_TOOL_H
#define SOS_SDCRYPT_TOOL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// XTS-AES-128 of `count` sectors from logical sector `lsector`. Returns 0 on success.
int sdcrypt_tool_xts(int encrypt, const uint8_t key[32], uint64_t lsector,
                     const uint8_t *in, uint8_t *out, unsigned count);
// Parses a header sector: 0 and the data offset, or -1 if it isn't one the tool knows.
int sdcrypt_tool_header(const uint8_t sector[512], uint32_t *offset);

// Decrypts `in`, from its current position to its end, into `out`, sector by sector from
// logical sector 0. *sectors: the whole sectors written; *extra: the bytes of a last partial
// sector, which is not written.
typedef enum {
    SDCRYPT_COPY_OK,
    SDCRYPT_COPY_READ_ERROR,    // reading `in` failed after *sectors sectors
    SDCRYPT_COPY_PARTIAL,       // `in` ended *extra bytes into a sector
    SDCRYPT_COPY_FAILED,        // decrypting or writing failed at sector *sectors
} sdcrypt_copy_t;
sdcrypt_copy_t sdcrypt_tool_copy(FILE *in, FILE *out, const uint8_t key[32], uint64_t *sectors,
                                 size_t *extra);

#endif
