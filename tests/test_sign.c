// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/sign.c: a signed copy is the image that is built signed, byte for byte but for the
// signature; what is refused; and that nothing which goes wrong leaves an <out> or an <out>.part
// (docs/design/signing.md §6, §10).

#include "files/sign.h"

#include "core/heaptag.h"
#include "core/k256.h"
#include "sign_fixture.h"

k1key_result_t __real_k1key_sign(const uint8_t *priv, const uint8_t *hash, uint8_t *sig);
k1key_result_t __wrap_k1key_sign(const uint8_t *priv, const uint8_t *hash, uint8_t *sig);

static tkey_t a, b;
static int spoil;                       // the next signature: 1 wrong, 2 not made

k1key_result_t __wrap_k1key_sign(const uint8_t *priv, const uint8_t *hash, uint8_t *sig) {
    k1key_result_t r = __real_k1key_sign(priv, hash, sig);
    CHECK(heap_tag_used(HEAP_FILES) < 12 * 1024);       // the files, not the key's text (4 KB) too
    if (spoil)
        sig[50] ^= 1;
    return spoil == 2 ? K1KEY_FAILED : r;
}

static bool sign(const char *line) { return run_in(sign_commands, line); }

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_ROOT, path, &st) == FS_OK;
}

static uint8_t got[1 << 16], want[1 << 16];

// /out.bin is what build() has in img[], but for r and s, which must be `k`'s signature.
static void is_as_built(const tkey_t *k) {
    updimg_t u;
    size_t n = 0;
    CHECK_EQ(fs_mem_get("/out.bin", got, sizeof(got), &n), FS_OK);
    CHECK_EQ(n, len);
    CHECK_EQ(updimg_parse(got, got + n - UPDIMG_TAIL, (uint32_t)n, IMG_MAX, &u), UPDIMG_OK);
    CHECK_EQ(k256_verify(k->pub, u.sig, u.hash), K256_GOOD);
    memcpy(got + u.hashed + 68, img + u.hashed + 68, 64);
    CHECK(!memcmp(got, img, len));
}

static void start(void) {
    board_reset();
    run_firmware(NULL);
    spoil = 0;
    put_key(&a, true, "/a.pem", 0600);
    build(16384, NULL, 2, PICO);
    put_image("/in.bin");
}

TEST(as_picotool_signs_it) {
    for (int was = 0; was < 2; was++)
        for (unsigned loads = 1; loads <= 2; loads++) {
            start();
            build(16384 + 4 * loads, was ? &b : NULL, loads, PICO);
            put_image("/in.bin");
            CHECK(sign("sign in.bin out.bin a.pem"));
            CHECK(!err[0]);
            SAYS(out, "in.bin: SOS v9.8.7-test, for a Pico 2 W with an Adalogger");
            SAYS(out, was ? ": that signature is replaced" : ", not signed");
            SAYS(out, "out.bin: signed with ");
            SAYS(logged, "sign: key ");
            build(16384 + 4 * loads, &a, loads, PICO);
            is_as_built(&a);
            CHECK(!there("/out.bin.part"));
            fs_stat_t st;
            CHECK_EQ(fs_stat(&FS_ROOT, "/out.bin", &st), FS_OK);
            CHECK_EQ(st.mode & 0777, 0644);
        }
}

TEST(warnings) {
    start();
    run_firmware(&a);
    build(8192, NULL, 2, NULL);
    put_image("/in.bin");
    CHECK(sign("sign in.bin out.bin a.pem"));
    SAYS(err, "this image names no board");
    SAYS(err, "this board trusts this key");
}

TEST(refused) {
    start();
    CHECK(!sign("sign in.bin out.bin"));
    SAYS(err, "usage");
    CHECK(!sign("sign in.bin in.bin a.pem"));
    SAYS(err, "in.bin: exists; not replaced");
    put_key(&a, false, "/a.pub", 0600);
    CHECK(!sign("sign in.bin out.bin a.pub"));
    SAYS(err, "only a public half");
    static const unsigned modes[] = {0640, 0604, 0620, 0601};
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.pem", modes[i]), FS_OK);
        CHECK(!sign("sign in.bin out.bin a.pem"));
        SAYS(err, "a.pem: others can read this private key: 'chmod 600' it first");
    }
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.pem", 0600), FS_OK);
    tkey_t m = {.pkey = mixed_key(&a, &b)};
    put_key(&m, true, "/m.pem", 0600);
    EVP_PKEY_free(m.pkey);
    CHECK(!sign("sign in.bin out.bin m.pem"));
    SAYS(err, "its public half is another key's");
    CHECK(!sign("sign nothere out.bin a.pem"));
    CHECK(!sign("sign a.pem out.bin a.pem"));
    SAYS(err, "a.pem: not an image");
    unhealthy = "trng";
    CHECK(!sign("sign in.bin out.bin a.pem"));
    SAYS(err, "health check trng failed");
    unhealthy = NULL;
    img[9000] ^= 4;
    put_image("/bad.bin");
    CHECK(!sign("sign bad.bin out.bin a.pem"));
    SAYS(err, "damaged");
    CHECK(!there("/out.bin") && !there("/out.bin.part"));
    // Someone's own .part is left alone.
    CHECK_EQ(fs_mem_put("/out.bin.part", "mine", 4), FS_OK);
    CHECK(!sign("sign in.bin out.bin a.pem"));
    SAYS(err, "out.bin.part: exists (move or remove it)");
    size_t n = 0;
    CHECK_EQ(fs_mem_get("/out.bin.part", got, sizeof(got), &n), FS_OK);
    CHECK_EQ(n, 4);
}

TEST(room_for_the_signature) {
    start();
    build(8192, NULL, 2, PICO);
    uint32_t tail = len - 8192, most = 2016 * 1024;
    build(most - UPDIMG_SIGN_ADDS - tail, NULL, 2, PICO);
    put_image("/in.bin");
    CHECK(sign("sign in.bin out.bin a.pem"));
    build(most - UPDIMG_SIGN_ADDS - tail + 4, NULL, 2, PICO);
    put_image("/in.bin");
    CHECK(!sign("sign in.bin out2.bin a.pem"));
    SAYS(err, "signed, it would be too large for its board");
}

TEST(a_wrong_signature_is_never_seen) {
    for (spoil = 1; spoil <= 2; spoil++) {
        int was = spoil;
        start();
        spoil = was;
        CHECK(!sign("sign in.bin out.bin a.pem"));
        SAYS(err, spoil == 1 ? "came out wrong, and was dropped" : "couldn't be made");
        CHECK(!there("/out.bin") && !there("/out.bin.part") && !logged[0]);
    }
    spoil = 0;
}

static int change_at;
static void change(int step) {
    if (step == change_at) {
        img[5000] ^= 1;
        put_image("/in.bin");
        img[5000] ^= 1;
    }
}

static bool dirs_moved;
static void move_dirs(int step) {
    (void)step;
    if (dirs_moved || !there("/in/out.bin.part"))
        return;
    dirs_moved = true;
    CHECK_EQ(fs_rename(&FS_ROOT, "/in", "/old", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/stash", "/in", 0), FS_OK);
}

TEST(another_file_in_the_temporarys_place_is_left) {
    start();
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/in"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/stash"), FS_OK);
    CHECK_EQ(fs_mem_put("/stash/out.bin.part", "theirs", 6), FS_OK);
    dirs_moved = false;
    at_step = move_dirs;
    CHECK(!sign("sign in.bin in/out.bin a.pem"));
    at_step = NULL;
    uint8_t kept[8];
    size_t n = 0;
    CHECK_EQ(fs_mem_get("/in/out.bin.part", kept, sizeof(kept), &n), FS_OK);
    CHECK(n == 6 && !memcmp(kept, "theirs", 6));
    CHECK(!there("/in/out.bin"));
    CHECK(dirs_moved && strstr(err, "sign: /in/out.bin.part is left: another file is in"));
}

TEST(stopped_and_failing) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_READ, FS_MEM_WRITE, FS_MEM_SYNC, FS_MEM_CLOSE,
                                      FS_MEM_RENAME, FS_MEM_SET_MODE};
    start();
    unsigned calls[7];
    for (int i = 0; i < 7; i++)
        calls[i] = fs_mem_calls(ops[i]);
    CHECK(sign("sign in.bin out.bin a.pem"));
    int all = steps;
    for (int i = 0; i < 7; i++)
        calls[i] = fs_mem_calls(ops[i]) - calls[i];
    CHECK_EQ(fs_remove(&FS_ROOT, "/out.bin"), FS_OK);
    for (cancel_at = 1; cancel_at <= all; cancel_at++) {
        CHECK(!sign("sign in.bin out.bin a.pem"));
        SAYS(err, "stopped");
        CHECK(!there("/out.bin") && !there("/out.bin.part") && !logged[0]);
    }
    cancel_at = 0;
    for (int i = 0; i < 7; i++)
        for (unsigned nth = 1; nth <= calls[i]; nth++) {
            fs_mem_fail(ops[i], nth, FS_IO);
            bool ok = sign("sign in.bin out.bin a.pem");
            fs_mem_fail(ops[i], 0, FS_OK);
            CHECK(!there("/out.bin.part"));
            if (ok)                             // a close of a file only read
                CHECK(ops[i] == FS_MEM_CLOSE && fs_remove(&FS_ROOT, "/out.bin") == FS_OK);
            CHECK(!there("/out.bin"));
        }
    // Another card, seen by the job or only by a stop: a file with the .part's name there stays.
    int kept = 0;
    for (swap_at = 1; swap_at <= all; swap_at++)
        for (int stop = 0; stop < 2; stop++) {
            cancel_at = stop ? swap_at : 0;
            CHECK(!sign("sign in.bin out.bin a.pem"));
            SAYS(err, stop ? "stopped" : FILES_CARD_CHANGED);
            CHECK(!there("/out.bin") && !logged[0]);
            if (there("/out.bin.part")) {
                kept++;
                CHECK_EQ(fs_remove(&FS_ROOT, "/out.bin.part"), FS_OK);
            }
        }
    CHECK(kept > 2 && kept % 2 == 0);
    cancel_at = swap_at = 0;
    // Full, wherever it gets full.
    size_t in_len = 16384 + 92, key_len = KEYFILE_PRIVATE_LEN;
    for (size_t room = 0; room < 16384 + 244; room += 4000) {
        fs_mem_set_capacity(in_len + key_len + room);
        CHECK(!sign("sign in.bin out.bin a.pem"));
        SAYS(err, fs_strerror(FS_NOSPC));
        CHECK(!there("/out.bin") && !there("/out.bin.part"));
    }
    fs_mem_set_capacity(32u << 20);
    // The input changed after it was checked, or while it was: never signed.
    at_step = change;
    for (change_at = 1; change_at <= all; change_at++) {
        put_image("/in.bin");
        bool ok = sign("sign in.bin out.bin a.pem");
        CHECK(!there("/out.bin.part"));
        if (ok) {                               // too late to matter, or before it was read at all
            memcpy(want, img, len);
            uint32_t was = len;
            size_t n = 0;
            CHECK_EQ(fs_mem_get("/out.bin", got, sizeof(got), &n), FS_OK);
            CHECK(!memcmp(got, want, 16384));
            len = was;
            CHECK_EQ(fs_remove(&FS_ROOT, "/out.bin"), FS_OK);
        } else {
            CHECK(!there("/out.bin"));
        }
    }
    at_step = NULL;
}

TEST_MAIN(wolfCrypt_Init(); a = make_key(); b = make_key(); RUN(as_picotool_signs_it); RUN(warnings);
          RUN(refused); RUN(room_for_the_signature); RUN(a_wrong_signature_is_never_seen);
          RUN(stopped_and_failing); RUN(another_file_in_the_temporarys_place_is_left); EVP_PKEY_free(a.pkey); EVP_PKEY_free(b.pkey); fs_mem_reset();
          wolfCrypt_Cleanup();)
