// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updrules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/slot.h"
#include "test.h"

#define MARK "SOS-UPDATE="

// Fed whole, by the byte, and cut in two anywhere: always what slot_find_record() finds.
static void same(const uint8_t *b, size_t n) {
    char want[64] = "";
    bool found = slot_find_record(b, n, MARK, want, sizeof(want));
    for (size_t cut = 0; cut <= n; cut++) {
        updrules_find_t f;
        updrules_find_start(&f, MARK);
        updrules_find(&f, b, cut);
        updrules_find(&f, b + cut, n - cut);
        CHECK_EQ(f.found, found);
        if (found && f.found)
            CHECK(!strcmp(f.text, want));
    }
}

TEST(finding) {
    static const char *const texts[] = {
        "SOS-UPDATE=a/b/1", "xxSOS-UPDATE=a/b/1", "SOSOS-UPDATE=a/b/1", "SOSOSOS-UPDATE=a/b/1",
        "SSOS-UPDATE=a/b/1", "SOS-SOS-UPDATE=a/b/1", "SOS-UPDATE=", "SOS-UPDATE=%s SOS-UPDATE=a/1",
        "SOS-UPDATE=SOS-UPDATE=c/d/2", "SOS-UPDATSOS-UPDATE=x/y/3", "SOS-UPDATE=a b", "",
        "SOS-UPDATE=a/SOS-UPDATE=b/c/1", "SOS-VERSION=v1", "SOS-UPDATE=\nSOS-UPDATE=k/1",
    };
    uint8_t b[128];
    for (unsigned i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        memset(b, 0, sizeof(b));
        memcpy(b, texts[i], strlen(texts[i]));
        same(b, strlen(texts[i]) + 1);          // with its NUL
        same(b, strlen(texts[i]));              // cut before it
        same(b, sizeof(b));
    }
    // Random mixtures of the mark's own characters.
    srand(1);
    for (int i = 0; i < 20000; i++) {
        size_t n = 0;
        while (n < 60) {
            static const char *const bits[] = {MARK, "SOS-UPDATE=", "S", "SOS", "SOS-", "a/b/1",
                                               "", " ", "O", "-UPDATE="};
            const char *p = bits[rand() % 10];
            memcpy(b + n, p, strlen(p) + 1);
            n += strlen(p) + (rand() % 4 == 0);
        }
        char want[64] = "";
        updrules_find_t f;
        updrules_find_start(&f, MARK);
        updrules_find(&f, b, n);
        CHECK_EQ(f.found, slot_find_record(b, n, MARK, want, sizeof(want)));
        CHECK(!f.found || !strcmp(f.text, want));
    }
}

static updrules_kind_t kind(const char *theirs) {
    char b[80];
    updrules_find_t f;
    snprintf(b, sizeof(b), MARK "%s", theirs);
    updrules_find_start(&f, MARK);
    updrules_find(&f, (const uint8_t *)b, strlen(b) + 1);
    return updrules_kind("plus2/adalogger/0", &f);
}

TEST(kinds) {
    CHECK_EQ(kind("plus2/adalogger/1"), UPDRULES_KIND_OK);
    CHECK_EQ(kind("plus2/adalogger/2"), UPDRULES_KIND_OK);
    CHECK_EQ(kind("plus2/adalogger/12"), UPDRULES_KIND_OK);
    CHECK_EQ(kind("plus2/adalogger/0"), UPDRULES_KIND_LEVEL);
    CHECK_EQ(kind("plus2/none/1"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus/adalogger/1"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus2/adalogger"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus2/adalogger/"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus2/adalogger/x"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus2/adalogger/1x"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("plus2/adalogger/1/1"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind("1"), UPDRULES_KIND_OTHER);
    CHECK_EQ(kind(""), UPDRULES_KIND_NONE);
}

TEST(keys) {
    updimg_t img = {.is_signed = true}, plain = {0};
    uint8_t own[64], other[64], hash[32];
    memset(own, 7, 64);
    memset(img.pubkey, 7, 64);
    memcpy(other, own, 64);
    other[63] ^= 1;
    memset(hash, 9, 32);
    bootkey_otp_t otp = {0};
    memcpy(otp.slot[1], hash, 32);
    // Without secure boot, the running image's key decides, whatever OTP holds.
    CHECK_EQ(updrules_key(&img, false, &otp, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_OK);
    CHECK_EQ(updrules_key(&img, false, NULL, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_OK);
    otp.valid = 2;
    CHECK_EQ(updrules_key(&img, false, &otp, hash, BOOTKEY_IMAGE_SIGNED, other), UPDRULES_KEY_OTHER);
    CHECK_EQ(updrules_key(&plain, false, &otp, hash, BOOTKEY_IMAGE_SIGNED, own),
             UPDRULES_KEY_UNSIGNED);
    CHECK_EQ(updrules_key(&img, false, &otp, hash, BOOTKEY_IMAGE_UNSIGNED, NULL), UPDRULES_KEY_NONE);
    CHECK_EQ(updrules_key(&plain, false, &otp, hash, BOOTKEY_IMAGE_UNSIGNED, NULL),
             UPDRULES_KEY_NONE);
    CHECK_EQ(updrules_key(&img, false, &otp, hash, BOOTKEY_IMAGE_NO_BLOCKS, NULL),
             UPDRULES_KEY_UNKNOWN);
    // With it, only OTP does: marked valid, and not revoked.
    CHECK_EQ(updrules_key(&img, true, &otp, hash, BOOTKEY_IMAGE_SIGNED, other), UPDRULES_KEY_OK);
    CHECK_EQ(updrules_key(&plain, true, &otp, hash, BOOTKEY_IMAGE_SIGNED, own),
             UPDRULES_KEY_UNSIGNED);
    CHECK_EQ(updrules_key(&img, true, NULL, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_UNKNOWN);
    otp.valid = 0;
    CHECK_EQ(updrules_key(&img, true, &otp, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_OTHER);
    otp.valid = otp.invalid = 2;
    CHECK_EQ(updrules_key(&img, true, &otp, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_OTHER);
    otp.invalid = 0;
    hash[0] ^= 1;
    CHECK_EQ(updrules_key(&img, true, &otp, hash, BOOTKEY_IMAGE_SIGNED, own), UPDRULES_KEY_OTHER);
}

TEST_MAIN(RUN(finding); RUN(kinds); RUN(keys);)
