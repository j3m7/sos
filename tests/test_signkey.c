// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/signkey.c: keys made, their files as OpenSSL reads them, hashes and public halves, the
// warnings, and that no failure leaves a file or replaces one (docs/design/signing.md §3, §5).

#include "files/signkey.h"

#include "sign_fixture.h"

static tkey_t a;

static bool signkey(const char *line) { return run_in(signkey_commands, line); }

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_ROOT, path, &st) == FS_OK;
}

static void hex_of(const uint8_t hash[32], char hex[65]) {
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", hash[i]);
}

TEST(a_new_key) {
    board_reset();
    run_firmware(&a);
    CHECK(signkey("signkey new k.pem"));
    CHECK(!err[0]);
    SAYS(out, "k.pem: a new signing key, readable by you alone\n  key hash   ");
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/k.pem", &st), FS_OK);
    CHECK_EQ(st.mode & 0777, 0600);
    // OpenSSL takes it, finds it whole, and its public half has the hash that was printed.
    char pem[1024], hex[65];
    size_t n = 0;
    CHECK_EQ(fs_mem_get("/k.pem", pem, sizeof(pem), &n), FS_OK);
    OPENSSL_BEGINS();
    BIO *b = BIO_new_mem_buf(pem, (int)n);
    tkey_t k = {.pkey = PEM_read_bio_PrivateKey(b, NULL, NULL, NULL)};
    BIO_free(b);
    CHECK(k.pkey != NULL);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new(k.pkey, NULL);
    CHECK_EQ(EVP_PKEY_check(c), 1);
    EVP_PKEY_CTX_free(c);
    uint8_t point[65];
    size_t got = 0;
    CHECK(EVP_PKEY_get_octet_string_param(k.pkey, OSSL_PKEY_PARAM_PUB_KEY, point, 65, &got) == 1);
    OPENSSL_ENDS();
    OPENSSL_GAVE(point, 65);
    CHECK_EQ(wc_Sha256Hash(point + 1, 64, k.hash), 0);
    hex_of(k.hash, hex);
    SAYS(out, hex);
    SAYS(logged, hex);
    // The same hash again, and the public half as OpenSSL writes it.
    CHECK(signkey("signkey k.pem"));
    CHECK(!strncmp(out, hex, 64) && !strcmp(out + 64, "\n") && !logged[0]);
    CHECK(signkey("signkey public k.pem"));
    n = pem_of(k.pkey, false, pem, sizeof(pem));
    CHECK(strlen(out) == n && !memcmp(out, pem, n));
    EVP_PKEY_free(k.pkey);
    // Never over a file, whatever is in it.
    char now[1024];
    size_t before, after;
    CHECK_EQ(fs_mem_get("/k.pem", pem, sizeof(pem), &before), FS_OK);
    CHECK(!signkey("signkey new k.pem"));
    SAYS(err, "k.pem: exists; not replaced");
    CHECK_EQ(fs_mem_get("/k.pem", now, sizeof(now), &after), FS_OK);
    CHECK(before == after && !memcmp(pem, now, before));
    CHECK(signkey("signkey new other.pem") && !strstr(out, hex));
}

TEST(warnings) {
    char hex[65];
    board_reset();
    run_firmware(NULL);
    card_encrypted = false;
    CHECK(signkey("signkey new k.pem"));
    SAYS(err, "this card isn't encrypted");
    put_key(&a, true, "/a.pem", 0640);
    put_key(&a, false, "/a.pub", 0644);
    CHECK(signkey("signkey a.pem"));
    SAYS(err, "others can read the private key in a.pem");
    SILENT(err, "trusts");
    CHECK(signkey("signkey a.pub") && !err[0]);
    hex_of(a.hash, hex);
    SAYS(out, hex);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.pem", 0600), FS_OK);
    CHECK(signkey("signkey a.pem") && !err[0]);
    run_firmware(&a);
    CHECK(signkey("signkey a.pem"));
    SAYS(err, "this board trusts this key");
    CHECK(signkey("signkey a.pub") && !err[0]);
    run_firmware(NULL);
    memcpy(otp.slot[0], a.hash, 32);
    CHECK(signkey("signkey a.pem") && !err[0]);         // not marked valid
    otp.valid = 1;
    CHECK(signkey("signkey public a.pem"));
    SAYS(err, "this board trusts this key");
    SILENT(out, "trusts");
    memcpy(dev_hash, a.hash, 32);
    CHECK(signkey("signkey a.pem"));
    SAYS(err, "a PUBLIC development key");
}

TEST(refused) {
    board_reset();
    run_firmware(NULL);
    CHECK(!signkey("signkey"));
    CHECK(!signkey("signkey new"));
    CHECK(!signkey("signkey a b"));
    CHECK(!signkey("signkey -x"));
    SAYS(err, "usage");
    CHECK(!signkey("signkey nothere"));
    unhealthy = "trng";
    CHECK(!signkey("signkey new k.pem"));
    SAYS(err, "health check trng failed");
    CHECK(!there("/k.pem"));
}

TEST(nothing_is_left_of_a_failure) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_WRITE, FS_MEM_SYNC, FS_MEM_CLOSE, FS_MEM_READ};
    board_reset();
    run_firmware(NULL);
    CHECK(signkey("signkey new k.pem"));
    int all = steps;
    CHECK_EQ(fs_remove(&FS_ROOT, "/k.pem"), FS_OK);
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        fs_mem_fail(ops[i], 1, FS_IO);
        CHECK(!signkey("signkey new k.pem"));
        fs_mem_fail(ops[i], 0, FS_OK);
        CHECK(!there("/k.pem") && !logged[0]);
    }
    for (cancel_at = 1; cancel_at <= all; cancel_at++) {
        CHECK(!signkey("signkey new k.pem"));
        SAYS(err, "stopped");
        CHECK(!there("/k.pem"));
    }
    cancel_at = 0;
    swap_at = 2;
    CHECK(!signkey("signkey new k.pem"));
    SAYS(err, FILES_CARD_CHANGED);
    CHECK(there("/k.pem"));             // that card's, if this were another: not ours to remove
    CHECK_EQ(fs_remove(&FS_ROOT, "/k.pem"), FS_OK);
    cancel_at = 2;                      // and stopped before the job has seen the change
    CHECK(!signkey("signkey new k.pem"));
    SAYS(err, "stopped");
    CHECK(there("/k.pem"));
    cancel_at = swap_at = 0;
    fs_mem_set_capacity(300);              // k.pem has 223 of them
    CHECK(!signkey("signkey new full.pem"));
    CHECK(!there("/full.pem"));
}

TEST_MAIN(wolfCrypt_Init(); a = make_key(); RUN(a_new_key); RUN(warnings); RUN(refused);
          RUN(nothing_is_left_of_a_failure); EVP_PKEY_free(a.pkey); fs_mem_reset(); wolfCrypt_Cleanup();)
