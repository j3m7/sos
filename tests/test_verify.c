// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/verify.c, and under it imgread.c, keyload.c and updtrust.c: what `verify` says of an image,
// whose key it names, and what makes it fail (docs/design/signing.md §7).

#include "files/verify.h"

#include "sign_fixture.h"

static tkey_t a, b;

static bool verify(const char *line) { return run_in(verify_commands, line); }

TEST(a_signed_image) {
    board_reset();
    run_firmware(&a);
    build(16384, &a, 2, PLUS);
    put_image("/s.bin");
    CHECK(verify("verify s.bin"));
    SAYS(out, "SOS v9.8.7-test, for a Pico Plus 2 W with an Adalogger\n");
    SAYS(out, "hash:       verified\n");
    SAYS(out, "signature:  verified\n");
    SAYS(out, "the running firmware's\n");
    SAYS(out, "would take it\n");
    SILENT(out, "WARNING");
    char hex[65];
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", a.hash[i]);
    SAYS(out, hex);

    put_key(&a, false, "/a.pub", 0644);
    put_key(&a, true, "/a.pem", 0600);
    put_key(&b, false, "/b.pub", 0644);
    CHECK(verify("verify s.bin a.pub") && !err[0]);
    CHECK(verify("verify s.bin a.pem") && !err[0]);
    SAYS(out, "the key in a.pem");
    CHECK(!verify("verify s.bin b.pub"));
    SAYS(out, "NOT the key in b.pub");
    SAYS(out, "signature:  verified");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.pem", 0644), FS_OK);
    CHECK(verify("verify s.bin a.pem"));
    SAYS(err, "warning: others can read the private key in a.pem");
}

TEST(whose_key) {
    board_reset();
    run_firmware(&b);
    build(8192, &a, 1, PLUS);
    put_image("/s.bin");
    CHECK(verify("verify s.bin"));
    SAYS(out, "not one this board knows\n");
    SAYS(out, "refuse it: it is signed with a key this board doesn't accept");
    memcpy(otp.slot[2], a.hash, 32);
    otp.valid = 4;
    CHECK(verify("verify s.bin"));
    SAYS(out, " in boot key slot 2\n");
    secure_boot = true;
    CHECK(verify("verify s.bin"));
    SAYS(out, "would take it");
    otp.invalid = 4;
    CHECK(verify("verify s.bin"));
    SAYS(out, "in boot key slot 2, revoked\n");
    SAYS(out, "refuse it");
    memcpy(dev_hash, a.hash, 32);
    CHECK(verify("verify s.bin"));
    SAYS(out, "WARNING: a PUBLIC development key");
    otp_unreadable = true;
    CHECK(verify("verify s.bin"));
    SAYS(out, "can't tell which key");
}

TEST(an_unsigned_image) {
    board_reset();
    run_firmware(NULL);
    build(8192, NULL, 2, PICO);
    put_image("/u.bin");
    CHECK(verify("verify u.bin"));
    SAYS(out, "for a Pico 2 W with an Adalogger\n");
    SAYS(out, "signature:  none: nothing vouches for this image\n");
    SAYS(out, "refuse it: it is for another board");
    own_record = "SOS-UPDATE=" PICO;
    CHECK(verify("verify u.bin"));
    SAYS(out, "would take it");
    run_firmware(&a);
    CHECK(verify("verify u.bin"));
    SAYS(out, "refuse it: it isn't signed");
    put_key(&a, false, "/a.pub", 0644);
    CHECK(!verify("verify u.bin a.pub"));
    build(8192, NULL, 2, NULL);
    put_image("/u.bin");
    CHECK(verify("verify u.bin"));
    SAYS(out, "for a board it doesn't name\n");
}

TEST(damage) {
    board_reset();
    run_firmware(&a);
    build(16384, &a, 2, PLUS);
    updimg_t u;
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len, IMG_MAX, &u), UPDIMG_OK);
    img[12000] ^= 1;
    put_image("/s.bin");
    CHECK(!verify("verify s.bin"));
    SAYS(out, "hash:       incorrect");
    SILENT(out, "signature");
    SAYS(out, "refuse it: it isn't as it was made");
    img[12000] ^= 1;
    img[u.hashed + 68 + 40] ^= 1;               // in s
    put_image("/s.bin");
    CHECK(!verify("verify s.bin"));
    SAYS(out, "hash:       verified");
    SAYS(out, "signature:  incorrect");
    SILENT(out, "key:");
    SAYS(out, "refuse it: it isn't as it was made");
}

TEST(what_is_no_image) {
    board_reset();
    run_firmware(&a);
    CHECK_EQ(fs_mem_put("/t", "text", 4), FS_OK);
    CHECK(!verify("verify t"));
    SAYS(err, "verify: t: not an image: its size is wrong");
    build(8192, &a, 2, PLUS);
    uint32_t whole = len;
    memset(img, 0, 4096);
    put_image("/s.bin");
    CHECK(!verify("verify s.bin"));
    SAYS(err, "not an image\n");
    build(8192, &a, 2, PLUS);
    img[8192 + 7] |= UPDIMG_FLAG;
    put_image("/s.bin");
    CHECK(!verify("verify s.bin"));
    SAYS(err, "a copy of a slot");
    // Sealed again, once and three times: a block more after the last one, with a signature or not.
    for (int times = 1; times <= 3; times += 2) {
        for (int with_key = 0; with_key < 2; with_key++) {
            build(8192, &a, 2, PLUS);
            for (int i = 0; i < times; i++) {
                static uint8_t more[1024];
                uint32_t n = whole - 8192;
                memcpy(more, img + 8192, n);
                if (!with_key)
                    more[7] = 0x10, more[6] = 0x21;
                memcpy(img + len, more, n);
                len += n;
            }
            put_image("/s.bin");
            CHECK(!verify("verify s.bin"));
            SAYS(err, "sealed again by picotool");
        }
    }
    build(8192, &a, 2, PLUS);
    len += 4;                                   // something after it, but no block
    put_image("/s.bin");
    CHECK(!verify("verify s.bin"));
    SAYS(err, "not one of SOS's builds");
    CHECK(!verify("verify nothere"));
    CHECK(!verify("verify"));
    SAYS(err, "usage");
    CHECK(!verify("verify a b c"));
}

TEST(the_boards_limits) {
    static const struct { const char *record; uint32_t most; } t[] = {
        {PICO, 2016 * 1024}, {NULL, 4056 * 1024}, {PLUS, 4096 * 1024}};
    board_reset();
    run_firmware(&a);
    build(8192, NULL, 2, PLUS);
    uint32_t tail = len - 8192;
    for (int i = 0; i < 3; i++) {
        build(t[i].most - tail, NULL, 2, t[i].record);
        CHECK_EQ(len, t[i].most);
        put_image("/u.bin");
        CHECK(verify("verify u.bin"));
        if (i == 2)
            break;
        build(t[i].most - tail + 4, NULL, 2, t[i].record);
        put_image("/u.bin");
        CHECK(!verify("verify u.bin"));
        SAYS(err, "too large for its board");
    }
    build(8192, NULL, 2, "other_board/adalogger/1");
    put_image("/u.bin");
    CHECK(!verify("verify u.bin"));
    SAYS(err, "a board this firmware doesn't know");
}

TEST(keys_that_are_none) {
    board_reset();
    run_firmware(&a);
    build(8192, &a, 2, PLUS);
    put_image("/s.bin");
    CHECK(!verify("verify s.bin nokey"));
    SAYS(err, "verify: nokey: ");
    CHECK(!verify("verify s.bin s.bin"));       // too large for a key
    SAYS(err, "no key in it");
    // One whose public half is another's.
    tkey_t m = {.pkey = mixed_key(&a, &b)};
    put_key(&m, true, "/m.pem", 0600);
    EVP_PKEY_free(m.pkey);
    CHECK(!verify("verify s.bin m.pem"));
    SAYS(err, "its public half is another key's");
}

static void shrink(int step) {
    if (step == 3)
        CHECK_EQ(fs_mem_put("/s.bin", img, 9000), FS_OK);
}

TEST(stopped_and_failing) {
    board_reset();
    run_firmware(&a);
    build(0x40000, &a, 2, PLUS);
    put_image("/s.bin");
    put_key(&a, true, "/a.pem", 0600);
    CHECK(verify("verify s.bin a.pem"));
    int all = steps;
    CHECK(all > 5);
    for (int i = 1; i <= all; i++) {
        cancel_at = i;
        CHECK(!verify("verify s.bin a.pem"));
        SAYS(err, "stopped");
        CHECK(!out[0]);
    }
    cancel_at = 0;
    swap_at = 3;
    CHECK(!verify("verify s.bin"));
    SAYS(err, FILES_CARD_CHANGED);
    swap_at = 0;
    unsigned before = fs_mem_calls(FS_MEM_READ);
    CHECK(verify("verify s.bin"));
    unsigned reads = fs_mem_calls(FS_MEM_READ) - before;
    for (unsigned i = 1; i <= reads; i += i < 5 ? 1 : 37) {
        fs_mem_fail(FS_MEM_READ, i, FS_IO);
        CHECK(!verify("verify s.bin"));
        SAYS(err, fs_strerror(FS_IO));
        CHECK(!out[0]);
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
    }
    at_step = shrink;
    CHECK(!verify("verify s.bin"));
    SAYS(err, "shorter than it was");
    CHECK_EQ(fs_mem_write_opens(), 0);
}

TEST_MAIN(wolfCrypt_Init(); a = make_key(); b = make_key(); RUN(a_signed_image); RUN(whose_key);
          RUN(an_unsigned_image); RUN(damage); RUN(what_is_no_image); RUN(the_boards_limits);
          RUN(keys_that_are_none); RUN(stopped_and_failing); EVP_PKEY_free(a.pkey); EVP_PKEY_free(b.pkey);
          fs_mem_reset(); wolfCrypt_Cleanup();)
