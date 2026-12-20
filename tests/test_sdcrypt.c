// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/sdcrypt.c (SD card encryption: header and sectors), with wolfCrypt
// built for the host, cross-checked against tools/host/sdcrypt.c (OpenSSL's libcrypto).

#define _GNU_SOURCE            // memmem
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "files/sdcrypt.h"

#include <wolfssl/wolfcrypt/memory.h>
#include "sdcrypt_tool.h"       // tools/host/sdcrypt.c, built with SDCRYPT_TOOL_NO_MAIN
#include "test.h"

static uint8_t devkey[32], other_devkey[32], card_id[16], nonce[12], data_key[32];

static void fill(uint8_t *p, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(seed + i * 37);
}

static void setup(void) {
    fill(devkey, sizeof(devkey), 1);
    fill(other_devkey, sizeof(other_devkey), 2);
    fill(card_id, sizeof(card_id), 3);
    fill(nonce, sizeof(nonce), 4);
    fill(data_key, sizeof(data_key), 5);
}

TEST(header_round_trip) {
    setup();
    uint8_t sector[512];
    CHECK_EQ(sdcrypt_header_build(sector, devkey, card_id, nonce, data_key), SDCRYPT_OK);
    CHECK(sdcrypt_is_header(sector));
    CHECK(!memcmp(sector, "SOS-CRYPT-CARD\0\0", 16));
    // The data key isn't stored in the clear.
    CHECK(memmem(sector, sizeof(sector), data_key, sizeof(data_key)) == NULL);
    for (int i = 100; i < 512; i++)
        CHECK_EQ(sector[i], 0);
    sdcrypt_info_t info;
    CHECK_EQ(sdcrypt_header_open(sector, devkey, &info), SDCRYPT_OK);
    CHECK_MEM(info.data_key, data_key, 32);
    CHECK_MEM(info.card_id, card_id, 16);
    CHECK_EQ(info.offset, SDCRYPT_OFFSET);
    // The host tool reads the same header.
    uint32_t offset = 0;
    CHECK_EQ(sdcrypt_tool_header(sector, &offset), 0);
    CHECK_EQ(offset, SDCRYPT_OFFSET);
}

TEST(header_rejected) {
    setup();
    uint8_t good[512], s[512];
    sdcrypt_info_t info;
    sdcrypt_header_build(good, devkey, card_id, nonce, data_key);

    // Another device's key: refused, nothing leaked into info.
    CHECK_EQ(sdcrypt_header_open(good, other_devkey, &info), SDCRYPT_WRONG_KEY);
    uint8_t zero[sizeof(info)] = {0};
    CHECK_MEM(&info, zero, sizeof(info));

    // Not a header: a plain card's MBR, or zeros.
    memset(s, 0, sizeof(s));
    s[510] = 0x55; s[511] = 0xaa;
    CHECK(!sdcrypt_is_header(s));
    CHECK_EQ(sdcrypt_header_open(s, devkey, &info), SDCRYPT_PLAIN);

    // Unknown version, cipher, wrap or offset.
    static const int fields[] = { 16, 17, 18, 20 };
    for (unsigned f = 0; f < sizeof(fields) / sizeof(fields[0]); f++) {
        memcpy(s, good, sizeof(s));
        s[fields[f]] ^= 0x02;
        CHECK_EQ(sdcrypt_header_open(s, devkey, &info), SDCRYPT_UNSUPPORTED);
    }

    // Any change to the authenticated fields, nonce, wrapped key or tag fails the tag.
    for (int i = 21; i < 100; i++) {           // (21-23: the offset, unsupported)
        memcpy(s, good, sizeof(s));
        s[i] ^= 0x01;
        int r = sdcrypt_header_open(s, devkey, &info);
        CHECK(r == SDCRYPT_WRONG_KEY || r == SDCRYPT_UNSUPPORTED);
        if (i >= 24)
            CHECK_EQ(r, SDCRYPT_WRONG_KEY);
    }
}

// Which copy of the header a card is opened from (sdcard.c reads sector 0 and the backup).
TEST(card_open_rules) {
    setup();
    static uint8_t good[512], other[512], damaged[512], mbr[512], junk[512];
    sdcrypt_info_t info;
    bool from_backup;
    sdcrypt_header_build(good, devkey, card_id, nonce, data_key);
    sdcrypt_header_build(other, other_devkey, card_id, nonce, data_key);
    memcpy(damaged, good, 512);
    damaged[90] ^= 0x10;                        // a bit in the tag: magic still there
    memset(mbr, 0, 512);
    mbr[510] = 0x55; mbr[511] = 0xaa;
    fill(junk, 512, 77);

    // Sector 0 opens: the backup isn't needed.
    CHECK_EQ(sdcrypt_card_open(good, good, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(!from_backup);
    CHECK_MEM(info.data_key, data_key, 32);
    CHECK_EQ(sdcrypt_card_open(good, NULL, devkey, &info, &from_backup), SDCRYPT_OK);

    // Sector 0 damaged but still a header: the backup opens the card (the review's case).
    CHECK_EQ(sdcrypt_card_open(damaged, good, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);
    CHECK_MEM(info.data_key, data_key, 32);
    // ...unsupported version in sector 0: same.
    memcpy(damaged, good, 512);
    damaged[16] = 9;
    CHECK_EQ(sdcrypt_card_open(damaged, good, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);
    // Sector 0 overwritten with junk (not a boot sector): the backup.
    CHECK_EQ(sdcrypt_card_open(junk, good, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);

    // Sector 0 unreadable (#561): the backup opens the card; with no backup header, plain (the
    // mount then finds no volume it can read); another device's backup: its reason.
    CHECK_EQ(sdcrypt_card_open(NULL, good, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);
    CHECK_MEM(info.data_key, data_key, 32);
    CHECK_EQ(sdcrypt_card_open(NULL, NULL, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK(!from_backup);
    CHECK_EQ(sdcrypt_card_open(NULL, junk, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK_EQ(sdcrypt_card_open(NULL, mbr, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK_EQ(sdcrypt_card_open(NULL, other, devkey, &info, &from_backup), SDCRYPT_WRONG_KEY);
    CHECK(!from_backup);

    // Sector 0 a boot sector/MBR: plain, whatever the backup says (a PC formatted the card, or a
    // plain card with an old header copy).
    CHECK_EQ(sdcrypt_card_open(mbr, good, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK(!from_backup);
    CHECK_EQ(sdcrypt_card_open(junk, mbr, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK_EQ(sdcrypt_card_open(junk, NULL, devkey, &info, &from_backup), SDCRYPT_PLAIN);

    // Neither copy opens: sector 0's reason, info wiped.
    uint8_t zero[sizeof(info)] = {0};
    memcpy(damaged, good, 512);
    damaged[90] ^= 0x10;
    CHECK_EQ(sdcrypt_card_open(damaged, damaged, devkey, &info, &from_backup), SDCRYPT_WRONG_KEY);
    CHECK_MEM(&info, zero, sizeof(info));
    CHECK_EQ(sdcrypt_card_open(other, other, devkey, &info, &from_backup), SDCRYPT_WRONG_KEY);
    CHECK_EQ(sdcrypt_card_open(damaged, NULL, devkey, &info, &from_backup), SDCRYPT_WRONG_KEY);
    // Sector 0 junk, backup another device's: the backup's reason.
    CHECK_EQ(sdcrypt_card_open(junk, other, devkey, &info, &from_backup), SDCRYPT_WRONG_KEY);
    CHECK(!from_backup);

    // No device key: a header can't be opened, a plain card is still plain.
    CHECK_EQ(sdcrypt_card_open(good, good, NULL, &info, &from_backup), SDCRYPT_NO_DEVKEY);
    CHECK_EQ(sdcrypt_card_open(mbr, NULL, NULL, &info, &from_backup), SDCRYPT_PLAIN);
}

TEST(sectors_round_trip) {
    setup();
    static sdcrypt_t c;
    static uint8_t plain[8 * 512], enc[8 * 512], buf[8 * 512];
    fill(plain, sizeof(plain), 9);
    CHECK(!sdcrypt_encrypt(&c, enc, plain, 0, 1));     // not started
    CHECK(sdcrypt_start(&c, data_key));
    static const uint32_t starts[] = { 0, 1, 8191, 123456789, 0xfffffff8u };
    for (unsigned k = 0; k < sizeof(starts) / sizeof(starts[0]); k++) {
        CHECK(sdcrypt_encrypt(&c, enc, plain, starts[k], 8));
        CHECK(memcmp(enc, plain, 512) != 0);
        // Each sector differs even with the same plaintext (the tweak is the sector number).
        CHECK(memcmp(enc, enc + 512, 512) != 0 || memcmp(plain, plain + 512, 512) != 0);
        memcpy(buf, enc, sizeof(buf));
        CHECK(sdcrypt_decrypt(&c, buf, starts[k], 8));       // in place
        CHECK_MEM(buf, plain, sizeof(plain));
        // Decrypting at the wrong sector number gives garbage.
        memcpy(buf, enc, 512);
        CHECK(sdcrypt_decrypt(&c, buf, starts[k] + 1, 1));
        CHECK(memcmp(buf, plain, 512) != 0);
    }
    // Same plaintext in every sector: still different ciphertext per sector.
    memset(plain, 0, sizeof(plain));
    CHECK(sdcrypt_encrypt(&c, enc, plain, 100, 8));
    for (int i = 1; i < 8; i++)
        CHECK(memcmp(enc, enc + i * 512, 512) != 0);
    sdcrypt_stop(&c);
    CHECK(!c.ready);
    CHECK(!sdcrypt_decrypt(&c, buf, 0, 1));
}

TEST(matches_openssl) {
    setup();
    static sdcrypt_t c;
    static uint8_t plain[4 * 512], dev[4 * 512], ossl[4 * 512];
    fill(plain, sizeof(plain), 11);
    CHECK(sdcrypt_start(&c, data_key));
    static const uint64_t starts[] = { 0, 7, 8192, 4000000000ull };
    for (unsigned k = 0; k < sizeof(starts) / sizeof(starts[0]); k++) {
        // Device encrypts, OpenSSL (aes-128-xts, plain64 tweak) decrypts, and the other way.
        CHECK(sdcrypt_encrypt(&c, dev, plain, (uint32_t)starts[k], 4));
        CHECK_EQ(sdcrypt_tool_xts(1, data_key, starts[k], plain, ossl, 4), 0);
        CHECK_MEM(dev, ossl, sizeof(dev));
        CHECK_EQ(sdcrypt_tool_xts(0, data_key, starts[k], dev, ossl, 4), 0);
        CHECK_MEM(ossl, plain, sizeof(plain));
    }
    sdcrypt_stop(&c);
}

// The driver may be handed any buffer, at any alignment (FatFs passed f_read/f_write's on).
TEST(unaligned_buffers) {
    setup();
    static sdcrypt_t c;
    static uint8_t raw_plain[2 * 512 + 8], raw_enc[2 * 512 + 8], ref[2 * 512];
    CHECK(sdcrypt_start(&c, data_key));
    for (int off = 1; off < 8; off += 2) {
        uint8_t *p = raw_plain + off, *e = raw_enc + off;
        fill(p, 2 * 512, (uint8_t)off);
        CHECK(sdcrypt_encrypt(&c, e, p, 42, 2));
        CHECK_EQ(sdcrypt_tool_xts(1, data_key, 42, p, ref, 2), 0);
        CHECK_MEM(e, ref, sizeof(ref));
        CHECK(sdcrypt_decrypt(&c, e, 42, 2));
        CHECK_MEM(e, p, 2 * 512);
    }
    sdcrypt_stop(&c);
}

#ifdef SDCRYPT_TOOL_PATH
// The whole recovery path: an image of an encrypted card as the device lays it out (header,
// backup, volume from sector 8192), decrypted by the sdcrypt tool with a key file.
TEST(tool_decrypts_image) {
    setup();
    static sdcrypt_t c;
    static uint8_t sector[512], plain[512], out[512];
    const unsigned volume = 64;                 // sectors of volume in the test image
    FILE *f = fopen("sdcrypt-test.img", "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    sdcrypt_header_build(sector, devkey, card_id, nonce, data_key);
    for (unsigned s = 0; s < SDCRYPT_OFFSET; s++) {
        static const uint8_t zero[512];
        fwrite(s == 0 || s == SDCRYPT_BACKUP ? sector : zero, 1, 512, f);
    }
    CHECK(sdcrypt_start(&c, data_key));
    for (unsigned s = 0; s < volume; s++) {
        fill(plain, 512, (uint8_t)s);
        sdcrypt_encrypt(&c, sector, plain, s, 1);
        fwrite(sector, 1, 512, f);
    }
    sdcrypt_stop(&c);
    fclose(f);
    f = fopen("sdcrypt-test.key", "w");
    for (int i = 0; i < 32; i++)
        fprintf(f, "%02x", data_key[i]);
    fprintf(f, "\n");
    fclose(f);

    CHECK_EQ(system(SDCRYPT_TOOL_PATH " decrypt sdcrypt-test.img sdcrypt-test.key "
                    "sdcrypt-test.out >/dev/null 2>&1"), 0);
    f = fopen("sdcrypt-test.out", "rb");
    CHECK(f != NULL);
    unsigned n = 0;
    while (f && fread(out, 1, 512, f) == 512) {
        fill(plain, 512, (uint8_t)n);
        CHECK_MEM(out, plain, 512);
        n++;
    }
    if (f)
        fclose(f);
    CHECK_EQ(n, volume);
    // A wrong-length key is refused.
    f = fopen("sdcrypt-test.key", "w");
    fprintf(f, "abcd\n");
    fclose(f);
    CHECK(system(SDCRYPT_TOOL_PATH " decrypt sdcrypt-test.img sdcrypt-test.key "
                 "sdcrypt-test.out >/dev/null 2>&1") != 0);
    remove("sdcrypt-test.img");
    remove("sdcrypt-test.key");
    remove("sdcrypt-test.out");
}

// file_size <path>: its size in bytes, or -1.
static long long file_size(const char *path) {
    struct stat st;
    return stat(path, &st) ? -1 : (long long)st.st_size;
}

// #480: the output is a new file, 0600 whatever the umask; the input can't be overwritten; an
// input cut partway through a sector is an error.
TEST(tool_output_rules) {
    setup();
    static sdcrypt_t c;
    static uint8_t sector[512], plain[512];
    const unsigned volume = 8;
    FILE *f = fopen("sdcrypt-rules.img", "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    sdcrypt_header_build(sector, devkey, card_id, nonce, data_key);
    for (unsigned s = 0; s < SDCRYPT_OFFSET; s++) {
        static const uint8_t zero[512];
        fwrite(s == 0 || s == SDCRYPT_BACKUP ? sector : zero, 1, 512, f);
    }
    CHECK(sdcrypt_start(&c, data_key));
    for (unsigned s = 0; s < volume; s++) {
        fill(plain, 512, (uint8_t)s);
        sdcrypt_encrypt(&c, sector, plain, s, 1);
        fwrite(sector, 1, 512, f);
    }
    sdcrypt_stop(&c);
    fclose(f);
    f = fopen("sdcrypt-rules.key", "w");
    for (int i = 0; i < 32; i++)
        fprintf(f, "%02x", data_key[i]);
    fprintf(f, "\n");
    fclose(f);
    long long size = file_size("sdcrypt-rules.img");
    CHECK_EQ(size, (long long)(SDCRYPT_OFFSET + volume) * 512);

#define TOOL SDCRYPT_TOOL_PATH " decrypt sdcrypt-rules.img sdcrypt-rules.key "
    // The input named as the output, directly or through a hard link: refused, input intact.
    CHECK(system(TOOL "sdcrypt-rules.img >/dev/null 2>&1") != 0);
    CHECK_EQ(file_size("sdcrypt-rules.img"), size);
    remove("sdcrypt-rules.link");
    CHECK_EQ(link("sdcrypt-rules.img", "sdcrypt-rules.link"), 0);
    CHECK(system(TOOL "sdcrypt-rules.link >/dev/null 2>&1") != 0);
    CHECK_EQ(file_size("sdcrypt-rules.img"), size);
    remove("sdcrypt-rules.link");
    // A good run, with a permissive umask: the output is 0600 all the same.
    remove("sdcrypt-rules.out");
    mode_t old = umask(0);
    CHECK_EQ(system(TOOL "sdcrypt-rules.out >/dev/null 2>&1"), 0);
    umask(old);
    struct stat st;
    CHECK_EQ(stat("sdcrypt-rules.out", &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0600u);
    CHECK_EQ(file_size("sdcrypt-rules.out"), (long long)volume * 512);
    // An existing output, the one just written: refused, left as it is.
    CHECK(system(TOOL "sdcrypt-rules.out >/dev/null 2>&1") != 0);
    CHECK_EQ(file_size("sdcrypt-rules.out"), (long long)volume * 512);
    // An image cut 100 bytes into its last sector: an error, the whole sectors written.
    CHECK_EQ(truncate("sdcrypt-rules.img", size - 412), 0);
    remove("sdcrypt-rules.out");
    CHECK(system(TOOL "sdcrypt-rules.out >/dev/null 2>&1") != 0);
    CHECK_EQ(file_size("sdcrypt-rules.out"), (long long)(volume - 1) * 512);
#undef TOOL
    remove("sdcrypt-rules.img");
    remove("sdcrypt-rules.key");
    remove("sdcrypt-rules.out");
}
#endif

// A stream that gives `left` bytes of zeros, then a read error (glibc's fopencookie).
static ssize_t failing_read(void *cookie, char *buf, size_t size) {
    size_t *left = cookie;
    if (*left == 0) {
        errno = EIO;
        return -1;
    }
    size_t n = size < *left ? size : *left;
    memset(buf, 0, n);
    *left -= n;
    return (ssize_t)n;
}

// #480: a read error partway through is reported, with the whole sectors before it written; the
// end of the input is not.
TEST(tool_copy_read_error) {
    uint8_t key[32];
    fill(key, sizeof(key), 7);
    size_t left = 70 * 512;                 // more than the copy's 64-sector buffer
    FILE *in = fopencookie(&left, "rb", (cookie_io_functions_t){ .read = failing_read });
    FILE *out = tmpfile();
    CHECK(in != NULL && out != NULL);
    if (!in || !out)
        return;
    uint64_t sectors = 99;
    size_t extra = 99;
    CHECK_EQ(sdcrypt_tool_copy(in, out, key, &sectors, &extra), SDCRYPT_COPY_READ_ERROR);
    CHECK_EQ(sectors, 70u);
    fclose(in);
    fclose(out);
    // The same without the error: all of it, and OK.
    char zeros[3 * 512] = {0};
    in = fmemopen(zeros, sizeof(zeros), "rb");
    out = tmpfile();
    CHECK_EQ(sdcrypt_tool_copy(in, out, key, &sectors, &extra), SDCRYPT_COPY_OK);
    CHECK_EQ(sectors, 3u);
    CHECK_EQ(extra, 0u);
    fclose(in);
    fclose(out);
    // Cut 10 bytes into a sector.
    in = fmemopen(zeros, 2 * 512 + 10, "rb");
    out = tmpfile();
    CHECK_EQ(sdcrypt_tool_copy(in, out, key, &sectors, &extra), SDCRYPT_COPY_PARTIAL);
    CHECK_EQ(sectors, 2u);
    CHECK_EQ(extra, 10u);
    fclose(in);
    fclose(out);
}

TEST(wipe) {
    uint8_t k[32];
    memset(k, 0xaa, sizeof(k));
    sdcrypt_wipe(k, sizeof(k));
    uint8_t zero[32] = {0};
    CHECK_MEM(k, zero, 32);
}

// The card key: HMAC-SHA256 keyed with the wrap base key, over the owner secret. The expected
// value was computed with Python's hmac/hashlib for base 40..5f and owner 80..9f.
TEST(wrap_key_known_answer) {
    uint8_t base[32], owner[32], key[32], other[32];
    static const uint8_t want[32] = {
        0xe0, 0x65, 0x67, 0x59, 0x4e, 0xfd, 0x01, 0x4c, 0x59, 0x14, 0x9b, 0x4c, 0xae, 0x2b, 0x95, 0xb1,
        0x02, 0x49, 0xc8, 0xf5, 0x0c, 0xac, 0xd6, 0x8a, 0xbd, 0x83, 0x71, 0xbb, 0xe0, 0x87, 0x9a, 0x95,
    };
    for (unsigned i = 0; i < 32; i++) {
        base[i] = (uint8_t)(0x40 + i);
        owner[i] = (uint8_t)(0x80 + i);
    }
    CHECK_EQ(sdcrypt_wrap_key(key, base, owner), SDCRYPT_OK);
    CHECK_MEM(key, want, sizeof(want));
    // Another owner (the configuration was erased and set up again): another key. Another board
    // (another base): another key.
    owner[31] ^= 1;
    CHECK_EQ(sdcrypt_wrap_key(other, base, owner), SDCRYPT_OK);
    CHECK(memcmp(key, other, 32) != 0);
    owner[31] ^= 1;
    base[0] ^= 1;
    CHECK_EQ(sdcrypt_wrap_key(other, base, owner), SDCRYPT_OK);
    CHECK(memcmp(key, other, 32) != 0);
}

// The configuration's id for /sys/owners (permissions.md §6): HMAC-SHA256 keyed by the owner
// secret over its own label, cut to 8 bytes (the answer from Python's hmac). Not the card key's
// first bytes, and another owner has another.
TEST(owners_id_known_answer) {
    uint8_t owner[32], id[SDCRYPT_OWNERS_ID_LEN], other[SDCRYPT_OWNERS_ID_LEN];
    static const uint8_t want[SDCRYPT_OWNERS_ID_LEN] = {
        0x52, 0x7d, 0x3b, 0xf9, 0xd5, 0x20, 0x52, 0x98,
    };
    for (unsigned i = 0; i < 32; i++)
        owner[i] = (uint8_t)(0x80 + i);
    CHECK_EQ(sdcrypt_owners_id(id, owner), SDCRYPT_OK);
    CHECK_MEM(id, want, sizeof(want));
    owner[31] ^= 1;
    CHECK_EQ(sdcrypt_owners_id(other, owner), SDCRYPT_OK);
    CHECK(memcmp(id, other, sizeof(id)) != 0);
}

// The cipher states are allocated (wolfCrypt's allocator): without memory each call says so,
// leaves nothing behind (no key, no info, a zeroed sector), and a card with a header isn't
// called locked or plain while one copy wasn't tried. With memory again, all is as before.
static int fail_allocs;
static wolfSSL_Malloc_cb real_malloc;
static wolfSSL_Free_cb real_free;
static wolfSSL_Realloc_cb real_realloc;

static void *failing_malloc(size_t n) {
    if (fail_allocs)
        return NULL;
    return real_malloc ? real_malloc(n) : malloc(n);
}

static void allocs_fail(bool on) {
    static bool saved;
    if (!saved)
        wolfSSL_GetAllocators(&real_malloc, &real_free, &real_realloc);
    saved = true;
    fail_allocs = on;
    wolfSSL_SetAllocators(on ? failing_malloc : real_malloc, real_free, real_realloc);
}

TEST(no_memory_for_the_cipher_state_is_said_and_leaves_nothing) {
    setup();
    uint8_t base[32], owner[32], key[32], s[512], other[512];
    sdcrypt_info_t info;
    bool from_backup;
    uint8_t zero_info[sizeof(info)] = {0}, zero_key[32] = {0}, zero_sector[512] = {0};
    memset(base, 0x11, sizeof(base));
    memset(owner, 0x22, sizeof(owner));
    CHECK_EQ(sdcrypt_header_build(s, devkey, card_id, nonce, data_key), SDCRYPT_OK);
    CHECK_EQ(sdcrypt_header_build(other, other_devkey, card_id, nonce, data_key), SDCRYPT_OK);

    allocs_fail(true);
    memset(key, 0x5a, sizeof(key));
    CHECK_EQ(sdcrypt_wrap_key(key, base, owner), SDCRYPT_NO_MEMORY);
    CHECK_MEM(key, zero_key, sizeof(key));
    uint8_t built[512];
    memset(built, 0x5a, sizeof(built));
    CHECK_EQ(sdcrypt_header_build(built, devkey, card_id, nonce, data_key), SDCRYPT_NO_MEMORY);
    CHECK_MEM(built, zero_sector, sizeof(built));
    memset(&info, 0x5a, sizeof(info));
    CHECK_EQ(sdcrypt_header_open(s, devkey, &info), SDCRYPT_NO_MEMORY);
    CHECK_MEM(&info, zero_info, sizeof(info));
    CHECK_EQ(sdcrypt_card_open(s, s, devkey, &info, &from_backup), SDCRYPT_NO_MEMORY);
    CHECK_MEM(&info, zero_info, sizeof(info));
    // Sector 0 refused without the cipher (a version this firmware doesn't know), and a backup
    // that couldn't be tried: not sector 0's reason, since the backup might open.
    uint8_t unknown[512];
    memcpy(unknown, s, sizeof(unknown));
    unknown[16] = 99;
    CHECK_EQ(sdcrypt_card_open(unknown, s, devkey, &info, &from_backup), SDCRYPT_NO_MEMORY);
    CHECK(!from_backup);
    // Needing no cipher: told as before.
    uint8_t plain[512] = {0};
    CHECK_EQ(sdcrypt_card_open(plain, plain, devkey, &info, &from_backup), SDCRYPT_PLAIN);
    CHECK_EQ(sdcrypt_card_open(s, s, NULL, &info, &from_backup), SDCRYPT_NO_DEVKEY);
    allocs_fail(false);

    CHECK_EQ(sdcrypt_wrap_key(key, base, owner), SDCRYPT_OK);
    CHECK(memcmp(key, zero_key, sizeof(key)) != 0);
    CHECK_EQ(sdcrypt_card_open(unknown, s, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);
    CHECK_EQ(sdcrypt_card_open(other, s, devkey, &info, &from_backup), SDCRYPT_OK);
    CHECK(from_backup);
    CHECK_MEM(info.data_key, data_key, sizeof(data_key));
}

// A card is locked by a change of owner: a header built under one owner's card key doesn't
// open under the next owner's.
TEST(another_owner_does_not_open_the_card) {
    setup();
    uint8_t base[32], owner[32], key_a[32], key_b[32], s[512];
    sdcrypt_info_t info;
    memset(base, 0x11, sizeof(base));
    memset(owner, 0x22, sizeof(owner));
    CHECK_EQ(sdcrypt_wrap_key(key_a, base, owner), SDCRYPT_OK);
    owner[0] ^= 0x80;
    CHECK_EQ(sdcrypt_wrap_key(key_b, base, owner), SDCRYPT_OK);
    CHECK_EQ(sdcrypt_header_build(s, key_a, card_id, nonce, data_key), SDCRYPT_OK);
    CHECK_EQ(sdcrypt_header_open(s, key_a, &info), SDCRYPT_OK);
    CHECK_EQ(sdcrypt_header_open(s, key_b, &info), SDCRYPT_WRONG_KEY);
}

// The header says which key wraps it: 2, the card key. A header with 1 (the device key that
// firmware before the owner secret kept in flash) is recognised and not opened, with or
// without a key, from sector 0 or the backup.
TEST(old_device_key_cards_are_not_opened) {
    setup();
    uint8_t s[512], junk[512];
    sdcrypt_info_t info;
    bool from_backup;
    CHECK_EQ(sdcrypt_header_build(s, devkey, card_id, nonce, data_key), SDCRYPT_OK);
    CHECK_EQ(s[18], 2);
    s[18] = 1;
    CHECK_EQ(sdcrypt_header_open(s, devkey, &info), SDCRYPT_OLD_WRAP);
    uint8_t zero[sizeof(info)] = {0};
    CHECK_MEM(&info, zero, sizeof(info));
    CHECK_EQ(sdcrypt_card_open(s, s, devkey, &info, &from_backup), SDCRYPT_OLD_WRAP);
    CHECK_EQ(sdcrypt_card_open(s, s, NULL, &info, &from_backup), SDCRYPT_OLD_WRAP);
    memset(junk, 0xa5, sizeof(junk));
    CHECK_EQ(sdcrypt_card_open(junk, s, devkey, &info, &from_backup), SDCRYPT_OLD_WRAP);
    CHECK(!from_backup);
}

TEST_MAIN(
    RUN(wrap_key_known_answer);
    RUN(owners_id_known_answer);
    RUN(no_memory_for_the_cipher_state_is_said_and_leaves_nothing);
    RUN(another_owner_does_not_open_the_card);
    RUN(old_device_key_cards_are_not_opened);
    RUN(header_round_trip);
    RUN(header_rejected);
    RUN(card_open_rules);
    RUN(sectors_round_trip);
    RUN(matches_openssl);
    RUN(unaligned_buffers);
#ifdef SDCRYPT_TOOL_PATH
    RUN(tool_decrypts_image);
    RUN(tool_output_rules);
#endif
    RUN(tool_copy_read_error);
    RUN(wipe);
)
