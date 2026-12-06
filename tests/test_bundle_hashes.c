// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The hashes the firmware embeds for the files `man install` and `timectl zone install` download
// (#991, #994): the header cmake/bundle_hashes.cmake generates must hold the SHA-256 of
// man/pages.tar.gz and tz/zones.bundle.gz as committed, or every download would be refused (or a
// stale one accepted). Generated here by the same CMake function the firmware build uses, then
// checked against the files themselves.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "sos_bundle_hashes.h"
#include "test.h"

// Whether `path` hashes to `embedded`, and is more than `least` bytes (the file, not an empty one).
static void check_file(const char *path, const uint8_t *embedded, size_t least) {
    FILE *f = fopen(path, "rb");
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
    CHECK(total > least);
    if (memcmp(digest, embedded, sizeof(digest))) {
        fprintf(stderr, "  %s doesn't match sos_bundle_hashes.h: configure again (cmake) after "
                "changing it\n", path);
        CHECK(!"the embedded hash is the file's");
    }
}

TEST(the_embedded_hash_is_the_committed_archives) {
    static const uint8_t embedded[WC_SHA256_DIGEST_SIZE] = SOS_MAN_ARCHIVE_SHA256;
    check_file(MAN_ARCHIVE, embedded, 1024);
}

TEST(the_embedded_hash_is_the_committed_zone_table) {
    static const uint8_t embedded[WC_SHA256_DIGEST_SIZE] = SOS_TZ_BUNDLE_SHA256;
    check_file(TZ_BUNDLE_GZ, embedded, 1024);
}

TEST_MAIN(
    RUN(the_embedded_hash_is_the_committed_archives);
    RUN(the_embedded_hash_is_the_committed_zone_table);
)
