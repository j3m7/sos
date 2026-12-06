// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The hash the firmware embeds for the archive `man install` downloads (#991): the header
// cmake/bundle_hashes.cmake generates must hold the SHA-256 of man/pages.tar.gz as committed,
// or every download would be refused (or a stale one accepted). Generated here by the same
// CMake function the firmware build uses, then checked against the file itself.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "sos_bundle_hashes.h"
#include "test.h"

TEST(the_embedded_hash_is_the_committed_archives) {
    static const uint8_t embedded[WC_SHA256_DIGEST_SIZE] = SOS_MAN_ARCHIVE_SHA256;
    FILE *f = fopen(MAN_ARCHIVE, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    wc_Sha256 sha;
    CHECK(wc_InitSha256(&sha) == 0);
    uint8_t buf[4096];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        wc_Sha256Update(&sha, buf, (word32)n);
        total += n;
    }
    fclose(f);
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    CHECK(wc_Sha256Final(&sha, digest) == 0);
    wc_Sha256Free(&sha);
    CHECK(total > 1024);                                // the archive, not an empty file
    if (memcmp(digest, embedded, sizeof(digest))) {
        fprintf(stderr, "  " MAN_ARCHIVE " doesn't match sos_bundle_hashes.h: configure again "
                "(cmake) after changing it\n");
        CHECK(!"the embedded hash is the archive's");
    }
}

TEST_MAIN(
    RUN(the_embedded_hash_is_the_committed_archives);
)
