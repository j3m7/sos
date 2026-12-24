// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/updwrite.c: an image written into a slot, with the power cut at every point, reads and
// writes that fail, and a file that changes meanwhile. Whatever happens, the slot holds either the
// whole image, on trial, or nothing the boot ROM would start.

#include "core/updwrite.h"

#include <setjmp.h>
#include <string.h>

#include "test.h"

#include "core/bootkey.h"
#include "core/updback.h"
#include "updimg_make.h"

#define SLOT   sizeof(img)
#define SECTOR 4096u
#define PAGE   256u

static uint8_t slot[SLOT + SECTOR], old[SLOT], want[SLOT];      // after the slot: the copy of the
                                                                // sector with the flag
static jmp_buf power;
static long cut;                        // pages erased or programmed until the power goes; -1 never
static long ops_done;
static bool torn;                       // the page the cut hits is left half done
static int fail_write, fail_file, writes, reads, flips;
static uint32_t flip_at;                // this byte of flash doesn't take:
static uint8_t flip_bits;               // these bits of it come out wrong
static int change_at;                   // the file changes at the nth read
static uint32_t change_byte;
static bool key_ok, kind_ok, sig_ok;
static int keys_asked, sigs_asked;
static uint32_t scanned;
static updwrite_t job;
static bool change_back;                // ... and is as before at the next read

// Not SHA-256: enough to see any change.
static uint32_t h[8];
static uint32_t hashed_bytes;
static void mix(const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++, hashed_bytes++)
        h[hashed_bytes % 8] = ((h[hashed_bytes % 8] ^ p[i]) + h[(hashed_bytes + 7) % 8]) * 16777619u;
}
static bool hash_start(void *c) { (void)c; memset(h, 1, sizeof(h)); hashed_bytes = 0; return true; }
static bool hash_add(void *c, const uint8_t *p, uint32_t n) { (void)c; mix(p, n); return true; }
static bool hash_end(void *c, uint8_t out[32]) { (void)c; memcpy(out, h, 32); return true; }

static void page_op(uint32_t at, const uint8_t *from) {     // from NULL: erase
    if (cut >= 0 && ops_done == cut) {
        if (torn)
            for (uint32_t i = 0; i < PAGE; i++)
                slot[at + i] = i % 2 ? slot[at + i] : from ? slot[at + i] & from[i] : 0xff;
        longjmp(power, 1);
    }
    ops_done++;
    for (uint32_t i = 0; i < PAGE; i++) {
        slot[at + i] = from ? slot[at + i] & from[i] : 0xff;
        if (from && flips && at + i == flip_at)
            slot[at + i] ^= flip_bits;
    }
}

static bool flash_write(void *c, uint32_t at, const uint8_t *p, uint32_t n) {
    (void)c;
    CHECK(at % SECTOR == 0 && at + SECTOR <= SLOT && n <= SECTOR);
    if (++writes == fail_write)
        return false;
    for (uint32_t i = 0; i < SECTOR; i += PAGE)
        page_op(at + i, NULL);
    for (uint32_t i = 0; i < n; i += PAGE) {
        uint8_t page[PAGE];
        memset(page, 0xff, sizeof(page));
        memcpy(page, p + i, n - i < PAGE ? n - i : PAGE);
        page_op(at + i, page);
    }
    return true;
}
static void flash_read(void *c, uint32_t at, uint8_t *p, uint32_t n) {
    (void)c;
    CHECK(at + n <= SLOT);
    memcpy(p, slot + at, n);
}
static bool file_read(void *c, uint32_t at, uint8_t *p, uint32_t n) {
    (void)c;
    if (++reads == fail_file || at + n > len)
        return false;
    if (reads == change_at)
        img[change_byte] ^= 1;
    memcpy(p, img + at, n);
    if (reads == change_at && change_back)
        img[change_byte] ^= 1;
    return true;
}
static bool key(void *c, const updimg_t *u) { (void)c; (void)u; keys_asked++; return key_ok; }
static bool signature(void *c, const updimg_t *u) {
    (void)c;
    CHECK(!memcmp(h, u->hash, 32));
    sigs_asked++;
    const uint8_t *good = want + len - 48 - 128;            // the key, then the signature
    return sig_ok && !memcmp(u->pubkey, good, 64) && !memcmp(u->sig, good + 64, 64);
}
static void scan(void *c, const uint8_t *b, uint32_t n) {
    (void)c;
    CHECK(change_at || !memcmp(b, img + scanned, n));
    scanned += n;
}
static bool kind(void *c) { (void)c; CHECK_EQ(scanned, job.img.hashed); return kind_ok; }
static const updwrite_ops_t ops = {file_read, flash_write, flash_read, hash_start, hash_add,
                                   hash_end, key, scan, kind, signature, NULL};

// `update back`: the file is the slot, and what was kept of it.
static updback_t bk;
static uint8_t first[SECTOR];
static bool back_read(void *c, uint32_t at, uint8_t *p, uint32_t n) {
    (void)c;
    updback_read(&bk, at, p, n);
    return true;
}
static bool back_keep(void *c, uint32_t at, const uint8_t *p, uint32_t n) {
    (void)c;
    CHECK(at % SECTOR == 0 && def + 7 - at < n);
    if (bk.copy)                        // it is what is read: never overwritten
        return true;
    for (uint32_t i = 0; i < SECTOR; i += PAGE)
        page_op(SLOT + i, NULL);
    for (uint32_t i = 0; i < n; i += PAGE)
        page_op(SLOT + i, p + i);
    return true;
}
static void back_scan(void *c, const uint8_t *b, uint32_t n) { (void)c; (void)b; scanned += n; }
static const updwrite_ops_t back_ops = {back_read, flash_write, flash_read, hash_start, hash_add,
                                        hash_end, key, back_scan, kind, signature, back_keep};

// The image, its hash filled in, over a slot that holds another image.
static void setup(uint32_t at, int sign) {
    make_image(at, sign, 2);
    uint32_t value = len - 12 - 32;
    hash_start(NULL);
    mix(img, value - 4 - (sign ? 132 : 0));
    memcpy(img + value, h, 32);
    memset(want, 0xff, sizeof(want));
    memcpy(want, img, len);
    want[def + 7] |= UPDIMG_FLAG;
    memcpy(slot, old, SLOT);
    memset(slot + SLOT, 0xff, SECTOR);
    cut = -1;
    ops_done = 0;
    torn = false;
    fail_write = fail_file = writes = reads = flips = change_at = keys_asked = sigs_asked = 0;
    scanned = 0;
    key_ok = kind_ok = sig_ok = true;
}

// What the boot ROM starts, going by its hash as it does at best without secure boot.
static bool starts(void) {
    static uint8_t s[SLOT];
    memcpy(s, slot, sizeof(s));
    bootkey_hash_t b;
    if (bootkey_image_hash(s, sizeof(s), 0x10000000u, &b) != BOOTKEY_HASH_OK)
        return false;
    s[b.block + 7] &= 0x7f;             // hashed as clear
    uint32_t mine[8], count = hashed_bytes;     // the job may be in the middle of a hash
    memcpy(mine, h, sizeof(h));
    hash_start(NULL);
    for (unsigned i = 0; i < b.loads; i++)
        mix(s + b.load[i].storage, b.load[i].size);
    mix(s + b.block, 4 * b.block_words);
    bool ok = !memcmp(h, b.value, 32);
    memcpy(h, mine, sizeof(h));
    hashed_bytes = count;
    return ok;
}

static updwrite_result_t run(void) {
    updwrite_start(&job, &ops, NULL, len, SLOT);
    updwrite_result_t r;
    uint32_t before = 0;
    int steps = 0;
    while ((r = updwrite_step(&job)) == UPDWRITE_MORE) {
        uint32_t now = updwrite_done(&job);
        CHECK(now >= before && now <= updwrite_total(&job));
        before = now;
        CHECK(!starts() || ops_done == 0);      // nothing to start until the end
        if (++steps > 100) {
            CHECK(false);
            break;
        }
    }
    CHECK(updwrite_step(&job) != UPDWRITE_MORE);
    return r;
}

// Where the last block falls: in one sector, across two (the flag in the first, then in the
// second), with the tail across two.
static const uint32_t defs[] = {12000, 12288 - 8, 12288 - 4, 12288, 12288 - 100, 12288 + 300, 8192};
#define DEFS (sizeof(defs) / sizeof(defs[0]))

TEST(written_whole) {
    for (unsigned d = 0; d < DEFS; d++)
        for (int sign = 0; sign < 2; sign++) {
            setup(defs[d], sign);
            CHECK(starts());                    // the old one, before
            CHECK_EQ(run(), UPDWRITE_DONE);
            uint32_t end = (len + SECTOR - 1) / SECTOR * SECTOR;
            CHECK_MEM(slot, want, end);
            CHECK_MEM(slot + end, old + end, SLOT - end);
            CHECK(starts());
            CHECK_EQ(sigs_asked, sign);
            CHECK_EQ(keys_asked, 1);
        }
}

// Whether the power went during `f`. In a function of its own, so that the loops around it keep
// their variables over the longjmp().
static __attribute__((noinline)) bool power_went(updwrite_result_t (*f)(void), updwrite_result_t *r) {
    if (setjmp(power))
        return true;
    *r = f();
    return false;
}

// The power goes at every page, cleanly or in the middle of it.
TEST(power_cut_anywhere) {
    updwrite_result_t r;
    for (unsigned d = 0; d < DEFS; d++)
        for (int half = 0; half < 2; half++) {
            setup(defs[d], 1);
            CHECK_EQ(run(), UPDWRITE_DONE);
            long all = ops_done;
            CHECK(all > 64);
            for (long at = 0; at < all; at++) {
                setup(defs[d], 1);
                cut = at;
                torn = half;
                CHECK(power_went(run, &r));
                if (at >= 1 || half)
                    CHECK(!starts());
                cut = -1;                       // and the next try makes it good
                ops_done = 0;
                scanned = 0;
                CHECK_EQ(run(), UPDWRITE_DONE);
                CHECK(starts());
            }
        }
}

// As the board does it: with the slot's own sector first, then with the copy.
static updwrite_result_t run_back(void) {
    updwrite_result_t r = UPDWRITE_NOT_IMAGE;
    for (int copy = 0; copy < 2; copy++) {
        scanned = 0;
        uint32_t size = updback_open(&bk, slot, first, slot + SLOT, SLOT, copy);
        if (!size)
            continue;
        updwrite_start_back(&job, &back_ops, NULL, size, SLOT);
        while ((r = updwrite_step(&job)) == UPDWRITE_MORE)
            CHECK(!job.erased || !starts());
        if (r == UPDWRITE_DONE || job.erased)
            break;
    }
    return r;
}

// A slot with the image as it was once confirmed: no flag, and its first sector maybe erased.
static void setup_back(uint32_t at, bool erased) {
    setup(at, 1);
    memset(slot, 0xff, SLOT);
    memcpy(slot, img, len);
    memcpy(first, img, SECTOR);
    if (erased)
        memset(slot, 0xff, SECTOR);
}

TEST(back_with_the_power_cut_anywhere) {
    updwrite_result_t r;
    for (unsigned d = 0; d < DEFS; d += 2)
        for (int erased = 0; erased < 2; erased++) {
            setup_back(defs[d], erased);
            CHECK_EQ(run_back(), UPDWRITE_DONE);
            CHECK_MEM(slot, want, SLOT);
            CHECK(starts());
            long all = ops_done;
            for (int half = 0; half < 2; half++)
                for (long at = 0; at < all; at++) {
                    setup_back(defs[d], erased);
                    cut = at;
                    torn = half;
                    CHECK(power_went(run_back, &r));
                    // What starts now is whole, and on trial or as it was before.
                    if (starts())
                        CHECK(!memcmp(slot, img, len) || !memcmp(slot, want, len));
                    for (long again = 0; again < all; again += 37) {    // and cut once more
                        static uint8_t then[sizeof(slot)];
                        memcpy(then, slot, sizeof(slot));
                        ops_done = 0;
                        cut = again;
                        if (!power_went(run_back, &r)) {
                            CHECK_EQ(r, UPDWRITE_DONE);                 // fewer writes than that
                            CHECK_MEM(slot, want, SLOT);
                        }
                        cut = -1;
                        CHECK_EQ(run_back(), UPDWRITE_DONE);
                        CHECK_MEM(slot, want, SLOT);
                        memcpy(slot, then, sizeof(slot));
                    }
                }
        }
}

TEST(back_refused) {
    setup_back(12000, true);
    memset(first, 0xff, SECTOR);                // nothing was kept
    CHECK_EQ(updback_open(&bk, slot, first, slot + SLOT, SLOT, false), 0);
    CHECK_EQ(ops_done, 0);
    for (uint32_t at = 0; at < len; at += at < def ? 61 : 1) {      // damaged anywhere
        setup_back(12000, true);
        if (at < SECTOR)
            first[at] ^= 1;
        else
            slot[at] ^= 1;
        CHECK(run_back() != UPDWRITE_DONE);
        CHECK(!job.erased);
        CHECK_EQ(ops_done, 0);
    }
    setup_back(12000, true);
    memcpy(first, old, SECTOR);                 // another image's
    CHECK(run_back() != UPDWRITE_DONE);
    CHECK_EQ(ops_done, 0);
    setup_back(12000, true);
    kind_ok = false;
    CHECK_EQ(run_back(), UPDWRITE_KIND);
    CHECK_EQ(ops_done, 0);
    setup_back(12000, true);
    sig_ok = false;
    CHECK_EQ(run_back(), UPDWRITE_SIGNATURE);
    CHECK_EQ(ops_done, 0);
}

TEST(refused_before_anything_is_erased) {
    setup(12000, 1);
    key_ok = false;
    CHECK_EQ(run(), UPDWRITE_KEY);
    CHECK_MEM(slot, old, SLOT);
    setup(12000, 1);
    img[def + 7] |= UPDIMG_FLAG;
    CHECK_EQ(run(), UPDWRITE_NOT_IMAGE);
    CHECK_EQ(job.why, UPDIMG_ON_TRIAL);
    CHECK_MEM(slot, old, SLOT);
    for (uint32_t n = 0; n <= UPDIMG_MIN; n += 1024) {      // short files: no read outside them
        setup(12000, 1);
        len = n;
        CHECK_EQ(run(), UPDWRITE_NOT_IMAGE);
        CHECK_MEM(slot, old, SLOT);
    }
    setup(12000, 1);
    kind_ok = false;
    CHECK_EQ(run(), UPDWRITE_KIND);
    CHECK_MEM(slot, old, SLOT);
    setup(12000, 1);
    sig_ok = false;
    CHECK_EQ(run(), UPDWRITE_SIGNATURE);
    CHECK_MEM(slot, old, SLOT);
    for (uint32_t at = 0; at < def; at += 61) {             // damaged anywhere
        setup(12000, 1);
        img[at] ^= 1;
        updwrite_result_t r = run();
        CHECK(r == UPDWRITE_HASH || r == UPDWRITE_NOT_IMAGE);
        CHECK(!job.erased);
        CHECK_MEM(slot, old, SLOT);
    }
    setup(12000, 1);
    updwrite_start(&job, &ops, NULL, len, len - 4);
    CHECK_EQ(updwrite_step(&job), UPDWRITE_NOT_IMAGE);
    CHECK_EQ(job.why, UPDIMG_SIZE);
}

TEST(failures_leave_nothing_to_start) {
    setup(12000, 1);
    run();
    int all_writes = writes, all_reads = reads;
    for (int n = 1; n <= all_writes; n++) {
        setup(12000, 1);
        fail_write = n;
        CHECK_EQ(run(), UPDWRITE_FLASH);
        CHECK_EQ(job.erased, n > 1);
        CHECK_EQ(starts(), n == 1);             // 1: nothing was erased
    }
    for (int n = 1; n <= all_reads; n++) {
        setup(12000, 1);
        fail_file = n;
        CHECK_EQ(run(), UPDWRITE_FILE);
        CHECK_EQ(starts(), !job.erased);
    }
}

// A byte that flash didn't take, anywhere: the first sector, the flag, the last block.
TEST(flash_that_does_not_take) {
    setup(12000, 1);
    uint32_t end = len, d = def;
    for (uint32_t at = 0; at < end; at += at >= d ? 1 : 97) {
        setup(12000, 1);
        flips = 1;
        flip_at = at;
        flip_bits = 0x10;
        updwrite_result_t r = run();
        CHECK(r == UPDWRITE_CHANGED || r == UPDWRITE_FLASH);
        CHECK(at >= def + 64 || !starts());     // the ROM's hash covers no more than that
        CHECK_EQ(slot[0], 0xff);                // the first sector is erased, whatever was wrong
    }
}

// The trial flag alone didn't take. The hash can't tell, as it is taken with the flag clear, and the
// ROM would start the image for good.
TEST(a_flag_that_is_not_there) {
    for (unsigned d = 0; d < DEFS; d++) {
        setup(defs[d], 1);
        flips = 1;
        flip_at = def + 7;
        flip_bits = UPDIMG_FLAG;
        CHECK_EQ(run(), UPDWRITE_FLASH);
        CHECK(!starts());
    }
}

// The file changes after a read of it, in any part.
TEST(a_file_that_changes) {
    setup(12000, 1);
    run();
    int all = reads;
    uint32_t end = len;
    for (int n = 2; n <= 2 * all; n++)          // the second half: for one read only
        for (uint32_t at = 0; at < end; at += n > all ? 67 : 41) {
            setup(12000, 1);
            change_back = n > all;
            change_at = change_back ? n - all : n;
            change_byte = at;
            updwrite_result_t r = run();
            if (r == UPDWRITE_DONE)
                CHECK(!memcmp(slot, want, end));            // it changed what had been read
            else
                CHECK_EQ(starts(), !job.erased);
        }
    change_back = false;
}

static void old_image(void) {                   // what the slot held: another whole image
    make_image(9000, 1, 2);
    uint32_t value = len - 12 - 32;
    hash_start(NULL);
    mix(img, value - 4 - 132);
    memcpy(img + value, h, 32);
    memcpy(old, img, sizeof(old));
}

TEST_MAIN(old_image(); RUN(written_whole); RUN(power_cut_anywhere);
          RUN(back_with_the_power_cut_anywhere); RUN(back_refused);
          RUN(refused_before_anything_is_erased); RUN(failures_leave_nothing_to_start);
          RUN(flash_that_does_not_take); RUN(a_flag_that_is_not_there);
          RUN(a_file_that_changes);)
