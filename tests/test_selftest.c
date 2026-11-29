// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/selftest.c, the `crypto` and `crypto-ssh` health checks' known-answer
// tests, against wolfSSL built for the host with the firmware's own settings
// (tests/wolfssh_host/user_settings.h, wolfssl_host): every vector passes, and a fault made in each
// test in turn (a flipped bit in what it computed, or a refusal test fed the unchanged input) is
// caught by that test. The heap is heaptag.c's, so a leak shows in its counters.

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/wc_port.h>

#include "core/heaptag.h"
#include "core/selftest.h"
#include "test.h"

// Run every test; the index of the first that failed (count if none) and its phrase.
static unsigned run_all(const char **why) {
    selftest_t *st = selftest_open();
    *why = st ? NULL : "no memory";
    unsigned i = 0;
    for (; st && i < selftest_count(); i++) {
        *why = selftest_run(st, i);
        if (*why)
            break;
    }
    selftest_close(st);
    return i;
}

TEST(all_pass) {
    const char *why = "";
    CHECK_EQ(run_all(&why), selftest_count());
    if (why)
        fprintf(stderr, "  failed: %s\n", why);
    CHECK(why == NULL);
    CHECK_EQ(selftest_count(), 17);
    CHECK_EQ(heap_tag_used(HEAP_NET), 0);           // the contexts are given back
}

// The options that decide which calls the tests must make are the firmware's (#242: the
// firmware blinded Curve25519 and the host didn't). Since #219 the firmware's Thumb-2 assembly
// has no blinding, and NO_CURVE25519_BLINDING keeps it off in every file; so here. The field
// code itself is the host's C code (the board's assembly can't run here), and RSA is SP's C
// code where the board has its assembly: the same sizes take the same SP path.
TEST(same_options_as_the_firmware) {
#ifdef WOLFSSL_CURVE25519_BLINDING
    CHECK(!"WOLFSSL_CURVE25519_BLINDING is on: not the firmware's Curve25519");
#endif
#if !defined(WOLFSSL_HAVE_SP_RSA) || !defined(WOLFSSL_SP_4096) || !defined(WOLFSSL_RSA_PUBLIC_ONLY)
    CHECK(!"not the firmware's RSA: SP RSA with 4096 bits, public key only");
#endif
#ifdef CURVE25519_SMALL
    CHECK(!"CURVE25519_SMALL: not the firmware's");
#endif
    CHECK(1);
}

TEST(each_fault_is_caught_where_it_is) {
    unsigned n = selftest_count();
    CHECK(n <= 24);
    const char *seen[24] = {0};
    static char copies[24][64];
    for (unsigned i = 0; i < n; i++) {
        selftest_fault((int)i);
        const char *why = NULL;
        CHECK_EQ(run_all(&why), i);                 // that test, not an earlier one
        CHECK(why != NULL);
        if (why) {
            snprintf(copies[i], sizeof(copies[i]), "%s", why);
            seen[i] = copies[i];
            fprintf(stderr, "  fault in %s: %s\n", selftest_info(i)->name, why);
        }
    }
    selftest_fault(-1);
    const char *why = "";
    CHECK_EQ(run_all(&why), n);                     // and cleared again
    CHECK_EQ(heap_tag_used(HEAP_NET), 0);
    // Some phrases that a person reads on the board.
    CHECK(seen[5] && !strcmp(seen[5], "aes-gcm accepted a changed ciphertext"));
    CHECK(seen[9] && !strcmp(seen[9], "ed25519 gave a wrong signature"));
    CHECK(seen[11] && !strcmp(seen[11], "ed25519 verify accepted a changed message"));
    CHECK(seen[12] && !strcmp(seen[12], "x25519 gave a wrong shared secret"));
    CHECK(seen[13] && !strcmp(seen[13], "rsa-2048 gave a wrong digest"));
    CHECK(seen[14] && !strcmp(seen[14], "rsa-2048 accepted a changed signature"));
    CHECK(seen[16] && !strcmp(seen[16], "rsa-4096 accepted a changed signature"));
    for (unsigned i = 0; i < n; i++)
        CHECK(seen[i] && strlen(seen[i]) < 64);    // each fits a check's text
}

// The boot subset: everything making keys and sealing at boot rely on, nothing slow.
TEST(boot_subset) {
    unsigned boot = 0;
    for (unsigned i = 0; i < selftest_count(); i++) {
        const selftest_info_t *t = selftest_info(i);
        bool slow = t->group == SELFTEST_ED_SIGN || t->group == SELFTEST_ED_VERIFY ||
                    t->group == SELFTEST_X25519 || t->group == SELFTEST_RSA;
        CHECK_EQ(t->boot, !slow);
        boot += t->boot;
    }
    CHECK_EQ(boot, 9);
    CHECK(selftest_info(selftest_count()) == NULL);
    selftest_t *st = selftest_open();
    CHECK(!strcmp(selftest_run(st, 99), "no such test"));
    selftest_close(st);
}

TEST(text_with_times) {
    char out[64];
    uint32_t us[SELFTEST_GROUPS] = {400, 1240, 300, 19300, 0, 0, 0};
    unsigned runs[SELFTEST_GROUPS] = {3, 3, 2, 1, 0, 0, 0};
    selftest_text(out, sizeof(out), 9, 21240, us, runs);
    CHECK(!strcmp(out, "9 known answers in 21 ms: sha 0.4 gcm 1.2 xts 0.3 ed-pub 19"));
    uint32_t us2[SELFTEST_GROUPS] = {0, 0, 0, 0, 19000, 112000, 52000};
    unsigned runs2[SELFTEST_GROUPS] = {0, 0, 0, 0, 1, 2, 1};
    selftest_text(out, sizeof(out), 4, 183000, us2, runs2);
    CHECK(!strcmp(out, "4 known answers in 183 ms: ed-sign 19 ed-verify 112 x25519 52"));
    // Whole groups only, when it doesn't fit.
    char small[40];
    selftest_text(small, sizeof(small), 4, 183000, us2, runs2);
    CHECK(!strcmp(small, "4 known answers in 183 ms: ed-sign 19"));
    // crypto-ssh with RSA: a 64-byte text keeps the groups that fit.
    uint32_t us3[SELFTEST_GROUPS] = {0, 0, 0, 0, 8000, 30000, 9000, 12000};
    unsigned runs3[SELFTEST_GROUPS] = {0, 0, 0, 0, 1, 2, 1, 4};
    selftest_text(out, sizeof(out), 8, 59000, us3, runs3);
    CHECK(!strcmp(out, "8 known answers in 59 ms: ed-sign 8.0 ed-verify 30 x25519 9.0"));
    unsigned runs4[SELFTEST_GROUPS] = {[SELFTEST_RSA] = 4};
    selftest_text(out, sizeof(out), 4, 12000, us3, runs4);
    CHECK(!strcmp(out, "4 known answers in 12 ms: rsa 12"));
}

TEST_MAIN(
    wolfCrypt_Init();
    RUN(same_options_as_the_firmware);
    RUN(all_pass);
    RUN(each_fault_is_caught_where_it_is);
    RUN(boot_subset);
    RUN(text_with_times);
    wolfCrypt_Cleanup();
)
