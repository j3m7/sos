// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/script/script_hash.c (sos.hash and sos.hmac on core 0), with wolfCrypt built for
// the host, against published test vectors: FIPS 180 ("abc", the million a's), RFC 2202
// (HMAC-SHA1) and RFC 4231 (HMAC-SHA2). sos.hashfile's file step (SCRIPT_HASH_FILE) reads a file
// through the file layer over its card in memory (src/fs/fs_mem.c, an ext4 card as the ext4
// backend shows it): in pieces, within its time budget, opened to read only, and the file closed
// and released however the hash ends.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "script/script_hash.h"
#include "test.h"

// --- one file and one directory on the layer's card in memory (fs_mem.c) ------------------------

static script_hash_t running;      // the script's

static const char *file_path = "/big.bin";
static size_t file_len;
static int holders;
static uint64_t now, tick = 1000;       // each time_us_64() call moves the clock on by tick

uint64_t time_us_64(void) {
    return now += tick;
}

files_hold_t files_hold(void) {
    holders++;
    return 7;                           // a token: given back unchanged
}

void files_release(files_hold_t hold) {
    CHECK_EQ(hold, 7);
    holders--;
}

static char hex[2 * SCRIPT_HASH_MAX + 1];

// Run a whole hash, the message in pieces of `piece` bytes (as core 1 sends it, 4 KB each); the
// digest in hex, or the error.
static const char *run(unsigned arg, const char *key, const char *msg, size_t len, size_t piece) {
    uint8_t out[SCRIPT_HASH_MAX];
    size_t n = 0;
    const char *err = script_hash_step(&running, SCRIPT_HASH_BEGIN, arg, (const uint8_t *)key, strlen(key), out,
                                    &n);
    for (size_t at = 0; !err && at < len; at += piece)
        err = script_hash_step(&running, SCRIPT_HASH_UPDATE, arg, (const uint8_t *)msg + at,
                            len - at < piece ? len - at : piece, out, &n);
    if (!err)
        err = script_hash_step(&running, SCRIPT_HASH_FINAL, arg, NULL, 0, out, &n);
    if (err)
        return err;
    for (size_t i = 0; i < n; i++)
        snprintf(hex + 2 * i, 3, "%02x", out[i]);
    return hex;
}

static const char *hash(unsigned alg, const char *msg) {
    return run(alg, "", msg, strlen(msg), 4096);
}

static const char *hmac(unsigned alg, const char *key, const char *msg) {
    return run(alg | SCRIPT_HASH_HMAC, key, msg, strlen(msg), 4096);
}

#define CHECK_HEX(got, want) CHECK(!strcmp((got), (want)))

static void hashes(void) {
    CHECK_HEX(hash(SCRIPT_HASH_SHA1, "abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK_HEX(hash(SCRIPT_HASH_SHA256, "abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_HEX(hash(SCRIPT_HASH_SHA256, ""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK_HEX(hash(SCRIPT_HASH_SHA384, "abc"),
              "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
              "8086072ba1e7cc2358baeca134c825a7");
    CHECK_HEX(hash(SCRIPT_HASH_SHA512, "abc"),
              "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
}

static void million_as_in_any_pieces(void) {
    static char as[1000000];
    memset(as, 'a', sizeof(as));
    static const char *const want =
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
    CHECK_HEX(run(SCRIPT_HASH_SHA256, "", as, sizeof(as), 4096), want);
    CHECK_HEX(run(SCRIPT_HASH_SHA256, "", as, sizeof(as), 1), want);   // one byte at a time
    CHECK_HEX(run(SCRIPT_HASH_SHA256, "", as, sizeof(as), 4093), want);
}

static void hmacs(void) {
    CHECK_HEX(hmac(SCRIPT_HASH_SHA1, "Jefe", "what do ya want for nothing?"),
              "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
    CHECK_HEX(hmac(SCRIPT_HASH_SHA256, "Jefe", "what do ya want for nothing?"),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    CHECK_HEX(hmac(SCRIPT_HASH_SHA384, "Jefe", "what do ya want for nothing?"),
              "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e"
              "8e2240ca5e69e2c78b3239ecfab21649");
    CHECK_HEX(hmac(SCRIPT_HASH_SHA512, "Jefe", "what do ya want for nothing?"),
              "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea250554"
              "9758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737");
    // An empty key is defined (it's padded with zeros like any short one): the RFC 2104 value,
    // not an error.
    CHECK_HEX(hmac(SCRIPT_HASH_SHA256, "", "x"),
              "4cbc96099a6467ce002461f10549b4898265ebe6188b45efacc44293516e62c4");
    CHECK_HEX(hmac(SCRIPT_HASH_SHA1, "", ""), "fbdb1d1b18aa6c08324b7d64b71fb76370690e1d");
    // RFC 4231 test case 6: a key longer than the block (131 bytes of 0xaa), hashed first.
    char key[132];
    memset(key, 0xaa, 131);
    key[131] = '\0';
    CHECK_HEX(hmac(SCRIPT_HASH_SHA256, key, "Test Using Larger Than Block-Size Key - Hash Key First"),
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

static void errors_and_memory(void) {
    uint8_t out[SCRIPT_HASH_MAX];
    size_t n;
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(!strcmp(script_hash_step(&running, SCRIPT_HASH_UPDATE, SCRIPT_HASH_SHA256, NULL, 0, out, &n),
                  "no hash running"));
    CHECK(!strcmp(script_hash_step(&running, SCRIPT_HASH_FINAL, SCRIPT_HASH_SHA256, NULL, 0, out, &n),
                  "no hash running"));
    CHECK(!strcmp(script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_ALGS, NULL, 0, out, &n),
                  "unknown hash"));
    CHECK(!strcmp(script_hash_step(&running, 9, SCRIPT_HASH_SHA256, NULL, 0, out, &n), "unknown step"));
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    // An unfinished hash holds its context until dropped, or until the next one begins.
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA512 | SCRIPT_HASH_HMAC, (const uint8_t *)"k", 1,
                         out, &n));
    CHECK(heap_tag_used(HEAP_LUA) > 0);
    CHECK_HEX(hash(SCRIPT_HASH_SHA1, "abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA256, NULL, 0, out, &n));
    script_hash_drop(&running);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    script_hash_drop(&running);             // nothing to drop: no harm
}

// Two scripts hash at once, a step of each in turn: neither's message or end is in the other's digest.
static void two_at_once(void) {
    script_hash_t other = {0};
    uint8_t a[SCRIPT_HASH_MAX], b[SCRIPT_HASH_MAX];
    size_t n;
    char text[2 * SCRIPT_HASH_MAX + 1];
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA256, NULL, 0, a, &n));
    CHECK(!script_hash_step(&other, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA1, NULL, 0, b, &n));
    CHECK(!script_hash_step(&running, SCRIPT_HASH_UPDATE, SCRIPT_HASH_SHA256, (const uint8_t *)"a", 1, a, &n));
    CHECK(!script_hash_step(&other, SCRIPT_HASH_UPDATE, SCRIPT_HASH_SHA1, (const uint8_t *)"abc", 3, b, &n));
    CHECK(!script_hash_step(&running, SCRIPT_HASH_UPDATE, SCRIPT_HASH_SHA256, (const uint8_t *)"bc", 2, a, &n));
    CHECK(!script_hash_step(&other, SCRIPT_HASH_FINAL, SCRIPT_HASH_SHA1, NULL, 0, b, &n));
    for (size_t i = 0; i < n; i++)
        snprintf(text + 2 * i, 3, "%02x", b[i]);
    CHECK_HEX(text, "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK(!script_hash_step(&running, SCRIPT_HASH_FINAL, SCRIPT_HASH_SHA256, NULL, 0, a, &n));
    for (size_t i = 0; i < n; i++)
        snprintf(text + 2 * i, 3, "%02x", a[i]);
    CHECK_HEX(text, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// sos.hashfile's requests as core 1 makes them: begin, file steps until one hashes nothing, final.
// The digest in hex, or the error; *steps, the file steps taken.
static const char *run_file(unsigned alg, const char *path, size_t cap, uint64_t budget_us,
                            int *steps) {
    static uint8_t buf[4096];
    uint8_t out[SCRIPT_HASH_MAX];
    size_t n = 0;
    uint64_t got, total = 0;
    *steps = 0;
    const char *err = script_hash_step(&running, SCRIPT_HASH_BEGIN, alg, NULL, 0, out, &n);
    while (!err) {
        err = script_hash_file(&running, &FS_USER, path, buf, cap, budget_us, &got);
        ++*steps;
        CHECK(holders == (int)fs_mem_open_files());     // held exactly while open
        CHECK_EQ(fs_mem_write_opens(), 0);              // opened to read only
        if (err || got == 0)
            break;
        total += got;
    }
    if (!err) {
        CHECK_EQ(total, file_len);
        err = script_hash_step(&running, SCRIPT_HASH_FINAL, alg, NULL, 0, out, &n);
    }
    if (err)
        return err;
    for (size_t i = 0; i < n; i++)
        snprintf(hex + 2 * i, 3, "%02x", out[i]);
    return hex;
}

static void file_put(const char *data, size_t len) {
    CHECK_EQ(fs_mem_put(file_path, data, len), FS_OK);
    file_len = len;
}

static void files(void) {
    int steps;
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/dir"), FS_OK);
    static char as[1000000];
    memset(as, 'a', sizeof(as));
    file_put(as, sizeof(as));
    static const char *const want =
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
    // A budget of one read per step (each read costs a tick or more): 245 pieces of 4 KB, then
    // the step that says the end.
    CHECK_HEX(run_file(SCRIPT_HASH_SHA256, file_path, 4096, 1, &steps), want);
    CHECK_EQ(steps, 246);
    // Ten reads a step; the piece that ends the file and the empty read in the same step, then
    // one more step that hashes nothing and closes it.
    CHECK_HEX(run_file(SCRIPT_HASH_SHA256, file_path, 4096, 10 * tick, &steps), want);
    CHECK_EQ(steps, 26);
    CHECK_HEX(run_file(SCRIPT_HASH_SHA256, file_path, 4093, 1, &steps), want);   // odd pieces
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(holders, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);

    file_put("abc", 3);
    CHECK_HEX(run_file(SCRIPT_HASH_SHA1, file_path, 4096, 1, &steps),
              "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK_HEX(run_file(SCRIPT_HASH_SHA512, file_path, 4096, 1, &steps),
              "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    file_put("", 0);
    CHECK_HEX(run_file(SCRIPT_HASH_SHA256, file_path, 4096, 1, &steps),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK_EQ(steps, 1);

    // Errors: each drops the hash and releases the file.
    CHECK(!strcmp(run_file(SCRIPT_HASH_SHA256, "/nothing", 4096, 1, &steps), "no such file"));
    CHECK(!strcmp(run_file(SCRIPT_HASH_SHA256, "/dir", 4096, 1, &steps), "is a directory"));
    // The root is no name to open: the layer says FS_INVAL for it (as FatFs's f_open() said
    // FR_INVALID_NAME); open_file()'s "/" case looks only at FS_NOENT.
    CHECK(!strcmp(run_file(SCRIPT_HASH_SHA256, "/", 4096, 1, &steps), "invalid name"));
    file_put(as, sizeof(as));
    fs_mem_fail(FS_MEM_READ, 4, FS_IO);         // three good reads, then the card fails
    CHECK(!strcmp(run_file(SCRIPT_HASH_SHA256, file_path, 4096, 1, &steps),
                  "the card failed a read or write (sd shows the counts)"));
    CHECK_EQ(steps, 4);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(holders, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    uint8_t buf[16];
    uint64_t got;
    CHECK(!strcmp(script_hash_file(&running, &FS_USER, file_path, buf, sizeof(buf), 1, &got), "no hash running"));
    uint8_t out[SCRIPT_HASH_MAX];
    size_t n;
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA256 | SCRIPT_HASH_HMAC, (const uint8_t *)"k", 1,
                         out, &n));
    CHECK(!strcmp(script_hash_file(&running, &FS_USER, file_path, buf, sizeof(buf), 1, &got), "no hash running"));

    // Stopped in the middle (Ctrl-C): the file stays open until the hash is dropped, or the next
    // one begins.
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA256, NULL, 0, out, &n));
    CHECK(!script_hash_file(&running, &FS_USER, file_path, buf, sizeof(buf), 1, &got));
    CHECK_EQ(got, sizeof(buf));
    CHECK_EQ(fs_mem_open_files(), 1);
    CHECK_EQ(holders, 1);
    script_hash_drop(&running);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(holders, 0);
    CHECK(!script_hash_step(&running, SCRIPT_HASH_BEGIN, SCRIPT_HASH_SHA256, NULL, 0, out, &n));
    CHECK(!script_hash_file(&running, &FS_USER, file_path, buf, sizeof(buf), 1, &got));
    CHECK_HEX(run_file(SCRIPT_HASH_SHA256, file_path, 4096, 1, &steps), want);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(holders, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST_MAIN(
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    RUN(hashes);
    RUN(million_as_in_any_pieces);
    RUN(hmacs);
    RUN(errors_and_memory);
    RUN(two_at_once);
    RUN(files);
)
