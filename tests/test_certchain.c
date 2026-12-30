// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for `tls roots add`'s building blocks (docs/design/tls-roots-add.md §11 phase 1),
// with wolfSSL built with the firmware's settings (tests/wolfssh_host):
// - src/tls/certcheck.c: what a certificate says, and whether one issued another;
// - src/tls/certchain.c: DER to PEM, and the new /certs/roots.pem;
// - src/tls/trust.c: a connection's trust anchors, the extra root in its own context only.
// Over the fixtures in tests/data/certs (tools/make-cert-fixtures.sh), valid until 2125. Built
// twice: as on a Pico 2 W (no PSRAM pool) and, as test_certchain_psram, over a pool
// (core/psheap.c over a buffer, docs/design/psram.md §7 phase 3, #1163), where the DER parsed from
// an old file and a PEM bundle's base64 are HEAP_BULK's.

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/cryptoheap.h"
#include "core/heaptag.h"
#ifdef SOS_CERTS_PSRAM
#include "core/psheap.h"
#endif
#include "tls/certbundle.h"
#include "tls/certchain.h"
#include "tls/certcheck.h"
#include "tls/certstore.h"
#include "time/timesync.h"
#include "tls/trust.h"
#include "tls/tls_roots.h"
#include "test.h"
#include "cert_tags.h"

// --- stand-ins for trust.c's firmware neighbours ---------------------------------------------

static bool clock_set = true;
bool timesync_clock_set(void) {
    return clock_set;
}

// wolfSSL reads the date with time() (XTIME): fake_now, when set, is "now" for it.
static time_t fake_now;
time_t time(time_t *t) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t now = fake_now ? fake_now : ts.tv_sec;
    if (t)
        *t = now;
    return now;
}

static char logged[1024];
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n, fmt, ap);
    va_end(ap);
    n = strlen(logged);
    if (n < sizeof(logged) - 1)
        strcat(logged, "\n");
}

static unsigned card_loads;
static const char *card_unused;         // why the card's approved file isn't used
static bool undated;                    // the last tls_trust_load()'s
static uint32_t refused;
uint32_t cryptoheap_refused(void) { return refused; }
int certstore_load(struct WOLFSSL_CTX *ctx, bool dates_ok, const char **unused, bool *is_undated) {
    (void)is_undated;
    *unused = card_unused;
    (void)dates_ok;
    (void)ctx;
    card_loads++;
    return 0;                           // no card file
}

// --- fixtures ---------------------------------------------------------------------------------

typedef struct {
    uint8_t der[4096];
    size_t len;
} cert_t;

static cert_t load(const char *name) {
    cert_t c = {.len = 0};
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.pem", CERTS_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "can't open %s\n", path);
        exit(1);
    }
    static uint8_t pem[16384];
    size_t n = fread(pem, 1, sizeof(pem), f);
    fclose(f);
    certbundle_cert_t certs[1];
    const char *why = NULL;
    static uint8_t der[16384];
    if (certbundle_parse(pem, n, der, sizeof(der), certs, 1, &why) != 1 ||
        certs[0].len > sizeof(c.der)) {
        fprintf(stderr, "%s: %s\n", path, why ? why : "too big");
        exit(1);
    }
    memcpy(c.der, der + certs[0].off, certs[0].len);
    c.len = certs[0].len;
    return c;
}

static cert_t root_a, inter_a, leaf_a, root_b, cross_a, expired_a, root_p, inter_p, leaf_p;

static void load_all(void) {
    root_a = load("root_a");
    inter_a = load("inter_a");
    leaf_a = load("leaf_a");
    root_b = load("root_b");
    cross_a = load("cross_a");
    expired_a = load("expired_a");
    root_p = load("root_p");
    inter_p = load("inter_p");
    leaf_p = load("leaf_p");
}

// A copy with one byte of the signature (the last bytes of the DER) flipped.
static cert_t tampered(const cert_t *c) {
    cert_t t = *c;
    t.der[t.len - 3] ^= 0x55;
    return t;
}

static bool link(const cert_t *issuer, const cert_t *cert, const char **why) {
    return certcheck_link(issuer->der, issuer->len, cert->der, cert->len, why);
}

// --- certcheck_info ---------------------------------------------------------------------------

TEST(info_root) {
    certcheck_info_t ci;
    const char *why = "unset";
    CHECK(certcheck_info(root_a.der, root_a.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "SOS Test Root A"));
    CHECK(!strcmp(ci.issuer_cn, "SOS Test Root A"));
    CHECK(ci.ca && ci.self_issued && ci.self_signed);
    CHECK(!strcmp(ci.key_type, "ECDSA"));
    CHECK_EQ(ci.key_bits, 256);
    CHECK(ci.not_before > 1700000000 && ci.not_after > 4800000000LL);  // ~2026 .. ~2125
    CHECK(!ci.aia_url[0] && !ci.aia_skipped);

    CHECK(certcheck_info(root_b.der, root_b.len, &ci, &why));
    CHECK(!strcmp(ci.key_type, "RSA"));
    CHECK_EQ(ci.key_bits, 2048);
    CHECK(ci.self_signed);
}

TEST(info_aia) {
    certcheck_info_t ci;
    const char *why = NULL;
    CHECK(certcheck_info(inter_a.der, inter_a.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "SOS Test Intermediate A"));
    CHECK(!strcmp(ci.issuer_cn, "SOS Test Root A"));
    CHECK(ci.ca && !ci.self_issued && !ci.self_signed);
    CHECK(!strcmp(ci.aia_url, "http://ca.test/root_a.crt"));

    // The leaf has an OCSP entry first: only caIssuers counts.
    CHECK(certcheck_info(leaf_a.der, leaf_a.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "test.example"));
    CHECK(!ci.ca);
    CHECK(!strcmp(ci.aia_url, "http://ca.test/inter_a.crt"));
}

TEST(info_cross_signed_is_not_self_signed) {
    // Root A's name and key, issued by root B: same subject as root A, not self-issued.
    certcheck_info_t ci;
    const char *why = NULL;
    CHECK(certcheck_info(cross_a.der, cross_a.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "SOS Test Root A"));
    CHECK(!strcmp(ci.issuer_cn, "SOS Test Root B"));
    CHECK(ci.ca && !ci.self_issued && !ci.self_signed);
}

TEST(info_tampered_root_is_not_self_signed) {
    cert_t t = tampered(&root_a);
    certcheck_info_t ci;
    const char *why = NULL;
    CHECK(certcheck_info(t.der, t.len, &ci, &why));      // still parses...
    CHECK(ci.self_issued && !ci.self_signed);            // ...but doesn't verify itself
}

TEST(info_fingerprint) {
    certcheck_info_t ci;
    const char *why = NULL;
    CHECK(certcheck_info(root_a.der, root_a.len, &ci, &why));
    uint8_t want[32];
    CHECK_EQ(wc_Sha256Hash(root_a.der, (word32)root_a.len, want), 0);
    CHECK_MEM(ci.sha256, want, 32);
}

TEST(info_garbage) {
    certcheck_info_t ci;
    const char *why = NULL;
    static const uint8_t junk[] = {0x30, 0x03, 0x02, 0x01, 0x05};
    CHECK(!certcheck_info(junk, sizeof(junk), &ci, &why));
    CHECK(why != NULL);
    why = NULL;
    CHECK(!certcheck_info(junk, 0, &ci, &why));
    CHECK(why != NULL);
    // Cut short.
    why = NULL;
    CHECK(!certcheck_info(root_a.der, root_a.len - 10, &ci, &why));
}

// --- certcheck_link ---------------------------------------------------------------------------

TEST(link_good) {
    const char *why = "unset";
    CHECK(link(&root_a, &inter_a, &why));
    CHECK(link(&inter_a, &leaf_a, &why));
    CHECK(link(&root_b, &cross_a, &why));
    CHECK(link(&root_a, &root_a, &why));                 // a root issues itself
    CHECK(link(&cross_a, &inter_a, &why));               // same key and name as root A
    CHECK(link(&root_p, &leaf_p, &why));                 // pathlen:0 allows a leaf
}

TEST(link_wrong_issuer) {
    const char *why = NULL;
    CHECK(!link(&root_b, &inter_a, &why));
    CHECK(why && strstr(why, "name"));
    why = NULL;
    CHECK(!link(&root_a, &leaf_a, &why));                // skips a level
    CHECK(why && strstr(why, "name"));
}

TEST(link_issuer_not_a_ca) {
    const char *why = NULL;
    CHECK(!link(&leaf_a, &inter_a, &why));
    CHECK(why && strstr(why, "isn't a CA"));
}

TEST(link_bad_signature) {
    // A tampered certificate: right names, wrong signature (a swapped AIA download, §5.2).
    cert_t t = tampered(&inter_a);
    const char *why = NULL;
    CHECK(!link(&root_a, &t, &why));
    CHECK(why != NULL);
}

TEST(link_expired) {
    const char *why = NULL;
    CHECK(!link(&root_a, &expired_a, &why));
    CHECK(why && strstr(why, "expired"));
    // Expired and tampered: still refused (whatever reason wolfSSL reports first).
    cert_t t = tampered(&expired_a);
    why = NULL;
    CHECK(!link(&root_a, &t, &why));
}

TEST(link_pathlen) {
    // A CA below a pathlen:0 CA.
    const char *why = NULL;
    CHECK(!link(&root_p, &inter_p, &why));
    CHECK(why && strstr(why, "path length"));
}

// --- certchain --------------------------------------------------------------------------------

static uint8_t file_out[CERTCHAIN_FILE_MAX];

// Parse `file` and check it holds exactly `n` certificates equal to `want`.
static bool holds(const uint8_t *file, size_t len, const cert_t *const *want, size_t n) {
    static uint8_t der[CERTCHAIN_FILE_MAX];
    certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    const char *why = NULL;
    size_t got = certbundle_parse(file, len, der, sizeof(der), certs, CERTBUNDLE_MAX_CERTS, &why);
    if (got != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (certs[i].len != want[i]->len || memcmp(der + certs[i].off, want[i]->der, want[i]->len))
            return false;
    return true;
}

TEST(pem_matches_openssl_layout) {
    char pem[8192];
    size_t n = certchain_pem(root_a.der, root_a.len, pem, sizeof(pem));
    CHECK(n > 0);
    CHECK_EQ(n, certchain_pem_len(root_a.len));
    CHECK(!strncmp(pem, "-----BEGIN CERTIFICATE-----\n", 28));
    CHECK(!strncmp(pem + n - 26, "-----END CERTIFICATE-----\n", 26));
    // Lines of 64 characters.
    const char *line2 = strchr(pem, '\n') + 1;
    CHECK(strchr(line2, '\n') - line2 == 64);
    // Byte for byte what openssl wrote (tests/data/certs/root_a.pem is openssl's PEM).
    char path[512];
    snprintf(path, sizeof(path), "%s/root_a.pem", CERTS_DIR);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (f) {
        char file[8192];
        size_t fn = fread(file, 1, sizeof(file), f);
        fclose(f);
        CHECK_EQ(fn, n);
        CHECK_MEM(file, pem, n);
    }
    // Too small a buffer, empty input.
    CHECK_EQ(certchain_pem(root_a.der, root_a.len, pem, n - 1), 0);
    CHECK_EQ(certchain_pem(root_a.der, 0, pem, sizeof(pem)), 0);
}

TEST(pem_lengths) {
    // Every remainder mod 3 and a line-length boundary (48 bytes = one full line).
    static const uint8_t bytes[100] = {0x30};
    char pem[1024];
    for (size_t len = 1; len <= 100; len++) {
        size_t n = certchain_pem(bytes, len, pem, sizeof(pem));
        CHECK_EQ(n, certchain_pem_len(len));
        CHECK(pem[n - 1] == '\n');
    }
}

TEST(comment_sanitized) {
    char out[CERTCHAIN_COMMENT_MAX + 1];
    certchain_comment("ISRG Root X1, added for example.org", out);
    CHECK(!strcmp(out, "ISRG Root X1, added for example.org"));
    certchain_comment("a\nb\rc\x1b[2Jd\x80", out);
    CHECK(!strcmp(out, "a?b?c?[2Jd?"));
    certchain_comment("x-----BEGIN CERTIFICATE-----y", out);
    CHECK(strstr(out, "--") == NULL);
    CHECK(!strcmp(out, "x- - -BEGIN CERTIFICATE- - -y"));
    certchain_comment("Apple Public EV Server RSA CA 1 - G1", out);
    CHECK(!strcmp(out, "Apple Public EV Server RSA CA 1 - G1"));       // single dashes stay
    char longtext[400];
    memset(longtext, 'n', sizeof(longtext) - 1);
    longtext[sizeof(longtext) - 1] = '\0';
    certchain_comment(longtext, out);
    CHECK_EQ(strlen(out), CERTCHAIN_COMMENT_MAX);
}

TEST(append_to_nothing) {
    const char *why = "unset";
    size_t n = certchain_append(NULL, 0, root_a.der, root_a.len, "SOS Test Root A, for test.example",
                                file_out, sizeof(file_out), &why);
    CHECK(n > 0);
    CHECK(why == NULL);
    CHECK(!strncmp((char *)file_out, "# SOS Test Root A, for test.example\n-----BEGIN", 46));
    const cert_t *want[] = {&root_a};
    CHECK(holds(file_out, n, want, 1));
}

TEST(append_to_pem_keeps_bytes) {
    const char *old = "# my roots\n# ISRG etc\n";
    static char oldfile[8192];
    char pem[4096];
    size_t pn = certchain_pem(root_b.der, root_b.len, pem, sizeof(pem));
    snprintf(oldfile, sizeof(oldfile), "%s%.*s# trailing, no newline", old, (int)pn, pem);
    size_t olen = strlen(oldfile);
    const char *why = NULL;
    size_t n = certchain_append((uint8_t *)oldfile, olen, root_a.der, root_a.len, "Root A",
                                file_out, sizeof(file_out), &why);
    CHECK(n > olen);
    CHECK_MEM(file_out, oldfile, olen);                  // the old file, byte for byte
    CHECK(file_out[olen] == '\n');                       // then the missing newline
    CHECK(!strncmp((char *)file_out + olen + 1, "# Root A\n", 9));
    const cert_t *want[] = {&root_b, &root_a};
    CHECK(holds(file_out, n, want, 2));
}

TEST(append_to_der_converts) {
    uint8_t old[8192];
    memcpy(old, root_b.der, root_b.len);
    memcpy(old + root_b.len, root_p.der, root_p.len);
    size_t olen = root_b.len + root_p.len;
    const char *why = NULL;
    size_t n = certchain_append(old, olen, root_a.der, root_a.len, "Root A", file_out,
                                sizeof(file_out), &why);
    CHECK(n > 0);
    CHECK(!strncmp((char *)file_out, "-----BEGIN CERTIFICATE-----\n", 28));   // now PEM
    const cert_t *want[] = {&root_b, &root_p, &root_a};
    CHECK(holds(file_out, n, want, 3));
}

TEST(append_refusals) {
    const char *why = NULL;
    // Already there.
    uint8_t first[8192];
    size_t fn = certchain_append(NULL, 0, root_a.der, root_a.len, "A", first, sizeof(first), &why);
    CHECK(fn > 0);
    why = NULL;
    CHECK_EQ(certchain_append(first, fn, root_a.der, root_a.len, "A", file_out, sizeof(file_out),
                              &why), 0);
    CHECK(why && strstr(why, "already"));
    // An old file that doesn't parse (a private key block, say).
    const char *bad = "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
    why = NULL;
    CHECK_EQ(certchain_append((const uint8_t *)bad, strlen(bad), root_a.der, root_a.len, "A",
                              file_out, sizeof(file_out), &why), 0);
    CHECK(why != NULL);
    // No room in a buffer the caller sized too small: not blamed on 64 KB (#534).
    why = NULL;
    CHECK_EQ(certchain_append(NULL, 0, root_a.der, root_a.len, "A", file_out, 100, &why), 0);
    CHECK(why && strstr(why, "no room") && !strstr(why, "64 KB"));
    // Nothing to add.
    why = NULL;
    CHECK_EQ(certchain_append(NULL, 0, root_a.der, 0, "A", file_out, sizeof(file_out), &why), 0);
    CHECK(why != NULL);
}

TEST(append_full_file) {
    // 32 certificates already: the 33rd is refused. DER back to back (root_b repeated is fine
    // for the parser, which counts blocks).
    static uint8_t old[CERTCHAIN_FILE_MAX];
    size_t olen = 0;
    for (int i = 0; i < CERTBUNDLE_MAX_CERTS; i++) {
        memcpy(old + olen, root_p.der, root_p.len);
        olen += root_p.len;
    }
    const char *why = NULL;
    CHECK_EQ(certchain_append(old, olen, root_a.der, root_a.len, "A", file_out, sizeof(file_out),
                              &why), 0);
    CHECK(why && strstr(why, "32"));
    // 31 is fine.
    why = NULL;
    size_t n = certchain_append(old, olen - root_p.len, root_a.der, root_a.len, "A", file_out,
                                sizeof(file_out), &why);
    CHECK(n > 0);
}

TEST(append_comment_cannot_inject) {
    // A name chosen by a server's operator, made to look like a PEM block: the result still
    // holds exactly the old certificates and the new one.
    char pem[4096];
    size_t pn = certchain_pem(root_b.der, root_b.len, pem, sizeof(pem));
    pem[pn] = '\0';
    char comment[8192];
    snprintf(comment, sizeof(comment), "evil\n%s", pem);
    const char *why = NULL;
    size_t n = certchain_append(NULL, 0, root_a.der, root_a.len, comment, file_out,
                                sizeof(file_out), &why);
    CHECK(n > 0);
    const cert_t *want[] = {&root_a};
    CHECK(holds(file_out, n, want, 1));
}

// --- trust.c: the extra root is that context's alone (§4.3) ----------------------------------

// wolfSSL's verdict on `cert` with the CAs of `ctx`.
static int verify_in(WOLFSSL_CTX *ctx, const cert_t *cert) {
    WOLFSSL_CERT_MANAGER *cm = wolfSSL_CTX_GetCertManager(ctx);
    return wolfSSL_CertManagerVerifyBuffer(cm, cert->der, (long)cert->len, WOLFSSL_FILETYPE_ASN1);
}

static WOLFSSL_CTX *new_ctx(const cert_t *extra) {
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    const char *what = NULL;
    const char *unused;
    if (ctx && tls_trust_load(ctx, extra ? extra->der : NULL, extra ? extra->len : 0, false,
                              &what, &unused, &undated) != WOLFSSL_SUCCESS) {
        fprintf(stderr, "tls_trust_load: %s\n", what ? what : "?");
        wolfSSL_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

TEST(extra_root_stays_in_its_context) {
    card_loads = 0;
    WOLFSSL_CTX *with = new_ctx(&root_a);
    CHECK(with != NULL);
    CHECK_EQ(card_loads, 1);                             // the card file is loaded too
    CHECK_EQ(verify_in(with, &inter_a), WOLFSSL_SUCCESS);

    // Another connection opened while the first is open, without the option: root A unknown.
    WOLFSSL_CTX *other = new_ctx(NULL);
    CHECK(other != NULL);
    CHECK(verify_in(other, &inter_a) != WOLFSSL_SUCCESS);

    wolfSSL_CTX_free(with);
    wolfSSL_CTX_free(other);

    // And one opened after the first is gone.
    WOLFSSL_CTX *after = new_ctx(NULL);
    CHECK(after != NULL);
    CHECK(verify_in(after, &inter_a) != WOLFSSL_SUCCESS);
    wolfSSL_CTX_free(after);
}

TEST(extra_root_bad) {
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    static const uint8_t junk[] = {0x30, 0x03, 0x02, 0x01, 0x05};
    const char *what = NULL;
    const char *unused;
    CHECK(tls_trust_load(ctx, junk, sizeof(junk), false, &what, &unused, &undated) != WOLFSSL_SUCCESS);
    CHECK(what && strstr(what, "extra"));
    wolfSSL_CTX_free(ctx);
}

TEST(extra_root_clock_not_set) {
    // Without the clock, a root's own dates are ignored when it's loaded (as for every root).
    clock_set = false;
    WOLFSSL_CTX *ctx = new_ctx(&root_a);
    CHECK(ctx != NULL);
    wolfSSL_CTX_free(ctx);
    clock_set = true;
}

// --- trust.c: with no root at all, nothing verifies (#1185) -----------------------------------

#if !TLS_BUILTIN_ROOTS
TEST(no_roots_trust_nothing) {
    // As the clock and the dates' waiver go: strict, clock unset, waived.
    for (int k = 0; k < 3; k++) {
        clock_set = k != 1;
        card_loads = 0;
        WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        CHECK(ctx != NULL);
        const char *what = NULL;
        const char *unused;
        card_unused = k ? NULL : "no SD card";
        CHECK_EQ(tls_trust_load(ctx, NULL, 0, k == 2, &what, &unused, &undated), WOLFSSL_SUCCESS);
        CHECK(unused == card_unused);                           // the card's reason, passed on
        CHECK_EQ(card_loads, 1);
        CHECK_EQ(verify_in(ctx, &inter_a), ASN_NO_SIGNER_E);
        CHECK(verify_in(ctx, &root_a) != WOLFSSL_SUCCESS);     // self-signed, not trusted
        wolfSSL_CTX_free(ctx);
    }
    clock_set = true;
}
#else
// --- trust.c, a build without a card: an expired built-in root doesn't take the others with it
// (#487) ---------------------------------------------------------------------------------------

// wolfSSL's verdict on built-in root `name` itself with the CAs of `ctx`: its own dates and
// whether its signer (itself) was loaded.
static int verify_builtin(WOLFSSL_CTX *ctx, const char *name) {
    for (unsigned i = 0; i < tls_root_count; i++)
        if (!strcmp(tls_roots[i].name, name)) {
            WOLFSSL_CERT_MANAGER *cm = wolfSSL_CTX_GetCertManager(ctx);
            return wolfSSL_CertManagerVerifyBuffer(cm, tls_roots[i].der,
                                                   (long)tls_roots[i].len, WOLFSSL_FILETYPE_ASN1);
        }
    return -1;
}

TEST(builtin_root_expired) {
    // 2036-01-01: ISRG Root X1 expired on 2035-06-04, the SSL.com root lasts until 2041.
    fake_now = 2082758400;
    logged[0] = '\0';
    WOLFSSL_CTX *ctx = new_ctx(&root_a);
    CHECK(ctx != NULL);
    CHECK(strstr(logged, "tls: built-in root ISRG Root X1 not used: expired") != NULL);
    CHECK(strstr(logged, "SSL.com") == NULL);
    if (ctx) {
        CHECK_EQ(verify_builtin(ctx, "SSL.com Root Certification Authority ECC"),
                 WOLFSSL_SUCCESS);
        CHECK_EQ(verify_in(ctx, &inter_a), WOLFSSL_SUCCESS);     // and a chain under root A
        wolfSSL_CTX_free(ctx);
    }
    // Logged once, not per connection.
    logged[0] = '\0';
    ctx = new_ctx(NULL);
    CHECK(ctx != NULL);
    CHECK(strstr(logged, "ISRG") == NULL);
    wolfSSL_CTX_free(ctx);

    // Clock unset: no dates checked, both load (and the next failure is logged again).
    clock_set = false;
    ctx = new_ctx(NULL);
    CHECK(ctx != NULL);
    wolfSSL_CTX_free(ctx);
    clock_set = true;
    fake_now = 0;
}

TEST(builtin_roots_all_expired) {
    // 2050: both have expired and the card has none: nothing to trust, the connection fails.
    fake_now = 2524608000;
    logged[0] = '\0';
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    const char *what = NULL;
    const char *unused;
    CHECK_EQ(tls_trust_load(ctx, NULL, 0, false, &what, &unused, &undated), ASN_AFTER_DATE_E);
    CHECK(undated);
    CHECK(what && !strcmp(what, "loading root certificate"));
    CHECK(strstr(logged, "SSL.com Root Certification Authority ECC not used: expired") != NULL);
    wolfSSL_CTX_free(ctx);
    fake_now = 0;
}

// Whichever of wolfSSL's allocations fails while they load: both roots, or the connection fails for
// want of memory, with nothing said of a root.
static unsigned long allocs, fail_at;
static bool fails(void) {
    bool yes = ++allocs == fail_at;
    refused += yes;
    return yes;
}
static void *f_malloc(size_t n) { return fails() ? NULL : malloc(n); }
static void *f_realloc(void *p, size_t n) { return fails() ? NULL : realloc(p, n); }

TEST(builtin_roots_out_of_memory) {
    CHECK_EQ(wolfSSL_SetAllocators(f_malloc, free, f_realloc), 0);
    logged[0] = '\0';
    unsigned short_of = 0;
    for (unsigned long k = 1; ; k++) {
        WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        CHECK(ctx != NULL);
        const char *what = NULL, *unused;
        allocs = 0;
        fail_at = k;
        int r = tls_trust_load(ctx, NULL, 0, true, &what, &unused, &undated);
        bool fired = allocs >= k;
        fail_at = 0;
        wolfSSL_CTX_free(ctx);
        if (!fired) {
            CHECK_EQ(r, WOLFSSL_SUCCESS);
            break;
        }
        CHECK_EQ(r, MEMORY_E);
        CHECK(what && !strcmp(what, "loading the trusted roots"));
        short_of++;
    }
    CHECK(short_of > 20);
    CHECK_EQ(logged[0], 0);
    CHECK_EQ(wolfSSL_SetAllocators(malloc, free, realloc), 0);
}

// #488: the NTS-KE retry with dates relaxed (tls_dates_waived()) loads the roots whatever their
// own dates say, on a set clock too.
TEST(builtin_roots_expired_load_relaxed) {
    fake_now = 2524608000;                  // 2050, as above
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    const char *what = NULL;
    const char *unused;
    undated = true;
    CHECK_EQ(tls_trust_load(ctx, NULL, 0, true, &what, &unused, &undated), WOLFSSL_SUCCESS);
    CHECK(!undated);
    wolfSSL_CTX_free(ctx);
    fake_now = 0;
}

#endif

TEST(root_error_text) {
    CHECK(!strcmp(tls_root_error(ASN_AFTER_DATE_E), "expired"));
    CHECK(!strcmp(tls_root_error(ASN_BEFORE_DATE_E), "not valid yet"));
    CHECK(!strcmp(tls_root_error(NOT_CA_ERROR), "not a CA certificate"));
    CHECK(!strcmp(tls_root_error(MEMORY_E), "out of memory"));
    CHECK(!strcmp(tls_root_error(ASN_PARSE_E), "can't be parsed as a certificate"));
    CHECK(!strcmp(tls_root_error(BUFFER_E), "can't be parsed as a certificate"));
    CHECK(!strcmp(tls_root_error(-1), "unsupported key type or size?"));
}

// #499 (F132): roots with keys under the minimums (RSA 2048, ECC 256 bits) are refused by
// name; RSA 2048 (root B), P-256 (root A) and the built-in P-384 and RSA 4096 are accepted.
TEST(weak_keys_refused) {
    cert_t weak_rsa = load("weak_rsa"), weak_ecc = load("weak_ecc");
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    int r = tls_load_root(ctx, weak_rsa.der, weak_rsa.len);
    CHECK_EQ(r, RSA_KEY_SIZE_E);
    CHECK(!strcmp(tls_root_error(r), "RSA key smaller than 2048 bits"));
    // P-224: with the 256-bit minimum the curve isn't built at all (ECC_MIN_KEY_SZ), so the
    // key doesn't decode; wolfSSL alone would have loaded it (its CA check is ineffective).
    r = tls_load_root(ctx, weak_ecc.der, weak_ecc.len);
    CHECK(r == ASN_OBJECT_ID_E || r == ECC_CURVE_OID_E || r == ECC_KEY_SIZE_E);
    CHECK(!strcmp(tls_root_error(r), "unsupported ECC curve (P-256 or larger only)") ||
          !strcmp(tls_root_error(r), "ECC key smaller than 256 bits"));
    CHECK_EQ(tls_load_root(ctx, root_b.der, root_b.len), WOLFSSL_SUCCESS);
    CHECK_EQ(tls_load_root(ctx, root_a.der, root_a.len), WOLFSSL_SUCCESS);
#if TLS_BUILTIN_ROOTS
    for (unsigned i = 0; i < tls_root_count; i++)
        CHECK_EQ(tls_load_root(ctx, tls_roots[i].der, tls_roots[i].len), WOLFSSL_SUCCESS);
#endif
    wolfSSL_CTX_free(ctx);
}

// Since wolfSSL 5.9.6 parsing a self-issued certificate verifies its signature, NO_VERIFY or not.
// SOS reads and loads roots without that (certread.h, WOLFSSL_CA_NO_SELF_SIG_VERIFY): each
// connection loads every root, in one pass of the main loop. The linker wraps the two verifies.
static unsigned verifies;
int __real_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key);
int __wrap_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key);
int __wrap_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key) {
    verifies++;
    return __real_wc_ecc_verify_hash(sig, siglen, hash, hashlen, res, key);
}
int __real_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key);
int __wrap_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key);
int __wrap_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key) {
    verifies++;
    return __real_wc_RsaSSL_VerifyInline(in, inLen, out, key);
}

TEST(roots_load_without_a_signature_check) {
    const cert_t *roots[] = {&root_a, &root_b};     // ECC and RSA, neither with an authority key id
    for (unsigned i = 0; i < 2; i++) {
        WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        CHECK(ctx != NULL);
        verifies = 0;
        CHECK(tls_root_is_ca(roots[i]->der, roots[i]->len));
        CHECK_EQ(tls_load_root(ctx, roots[i]->der, roots[i]->len), WOLFSSL_SUCCESS);
        CHECK_EQ(verifies, 0);
        wolfSSL_CTX_free(ctx);
    }
    WOLFSSL_CTX *ctx = new_ctx(NULL);               // the built-in ones
    CHECK(ctx != NULL);
    CHECK_EQ(verifies, 0);
    wolfSSL_CTX_free(ctx);
    // The wraps do count: a leaf is verified, and `tls roots add` still asks a root to verify itself.
    const char *why = NULL;
    CHECK(link(&inter_a, &leaf_a, &why));
    CHECK(verifies > 0);
    verifies = 0;
    certcheck_info_t ci;
    CHECK(certcheck_info(root_b.der, root_b.len, &ci, &why) && ci.self_signed);
    CHECK(verifies > 0);
}

// wolfSSL writes a backslash before a slash, plus or backslash in a name: the CN is shown without it, and a
// "/CN=" inside another component isn't one.
TEST(info_name_with_a_slash) {
    cert_t root_s = load("root_s");
    certcheck_info_t ci;
    const char *why = NULL;
    CHECK(certcheck_info(root_s.der, root_s.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "SOS A/B+C\\D"));
    CHECK(!strcmp(ci.issuer_cn, "SOS A/B+C\\D"));
}

// #1145: a root with serial number 0 (Go Daddy's and Starfield's G2 roots, among Mozilla's) is
// a root like any other: described, self-signed, loaded, and what it issued verifies. A
// serial of 0 below a root is taken too (WOLFSSL_ASN_ALLOW_0_SERIAL, config/user_settings.h).
TEST(serial_zero) {
    cert_t root_z = load("root_z"), leaf_z = load("leaf_z"), zero_z = load("zero_z");
    certcheck_info_t ci;
    const char *why = "unset";
    CHECK(certcheck_info(root_z.der, root_z.len, &ci, &why));
    CHECK(!strcmp(ci.subject_cn, "SOS Test Root Z"));
    CHECK(ci.ca && ci.self_issued && ci.self_signed);
    CHECK(tls_root_is_ca(root_z.der, root_z.len));
    CHECK(link(&root_z, &root_z, &why));
    CHECK(link(&root_z, &leaf_z, &why));
    CHECK(link(&root_z, &zero_z, &why));
    CHECK(!link(&root_a, &leaf_z, &why));                // and only what it issued

    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    CHECK(verify_in(ctx, &leaf_z) != WOLFSSL_SUCCESS);   // not before the root is trusted
    CHECK_EQ(tls_load_root(ctx, root_z.der, root_z.len), WOLFSSL_SUCCESS);
    CHECK_EQ(verify_in(ctx, &leaf_z), WOLFSSL_SUCCESS);
    CHECK_EQ(verify_in(ctx, &zero_z), WOLFSSL_SUCCESS);
    cert_t bad = tampered(&zero_z);
    CHECK(verify_in(ctx, &bad) != WOLFSSL_SUCCESS);
    wolfSSL_CTX_free(ctx);

    // As the one root of a connection (`tls roots add`'s second connection).
    WOLFSSL_CTX *with = new_ctx(&root_z);
    CHECK(with != NULL);
    if (with) {
        CHECK_EQ(verify_in(with, &leaf_z), WOLFSSL_SUCCESS);
        wolfSSL_CTX_free(with);
    }
}

// #534 (F136): appending to a DER file of two roots, with the buffer certchain_append_cap()
// sizes: DER is written again as PEM, about 1.37 times. The old sizing (old file + new PEM)
// fell short and blamed 64 KB.
TEST(append_to_der_with_the_computed_cap) {
    static uint8_t old[8192];
    size_t old_len = 0;
    memcpy(old, root_a.der, root_a.len);
    old_len += root_a.len;
    memcpy(old + old_len, root_b.der, root_b.len);
    old_len += root_b.len;
    size_t cap = certchain_append_cap(old, old_len, root_p.len);
    size_t old_cap = old_len + certchain_pem_len(root_p.len) + CERTCHAIN_COMMENT_MAX + 8;
    CHECK(cap > old_cap);                       // what certadd.c used to allocate was too small
    uint8_t *out = malloc(cap);
    CHECK(out != NULL);
    const char *why = NULL;
    size_t n = certchain_append(old, old_len, root_p.der, root_p.len, "root P", out, cap, &why);
    CHECK(n > 0 && n <= cap);
    const cert_t *want[] = {&root_a, &root_b, &root_p};
    CHECK(holds(out, n, want, 3));
    // The old sizing: refused, and no longer blamed on 64 KB.
    n = certchain_append(old, old_len, root_p.der, root_p.len, "root P", out, old_cap, &why);
    CHECK_EQ(n, 0);
    CHECK(why && !strstr(why, "64 KB"));
    free(out);
    // A PEM file is copied as it is: the cap covers it too.
    char pem[4096];
    size_t pl = certchain_pem(root_a.der, root_a.len, pem, sizeof(pem));
    cap = certchain_append_cap((const uint8_t *)pem, pl, root_p.len);
    out = malloc(cap);
    n = certchain_append((const uint8_t *)pem, pl, root_p.der, root_p.len, "root P", out, cap,
                         &why);
    CHECK(n > 0 && n <= cap);
    free(out);
}

// #534 (F141): only the two forms RFC 5280 uses are read; any other is no date (not 1970).
TEST(cert_dates) {
    int64_t t;
    CHECK(certcheck_date((const uint8_t *)"250601120000Z", 13, &t));
    CHECK_EQ(t, 1748779200);
    CHECK(certcheck_date((const uint8_t *)"20250601120000Z", 15, &t));
    CHECK_EQ(t, 1748779200);
    CHECK(!certcheck_date((const uint8_t *)"2506011200000Z", 14, &t));    // 14 bytes
    CHECK_EQ(t, 0);
    CHECK(!certcheck_date((const uint8_t *)"250601120000+", 13, &t));     // no Z
    CHECK(!certcheck_date(NULL, 13, &t));
}

#ifdef SOS_CERTS_PSRAM
// --- over a PSRAM pool (test_certchain_psram; psram.md §7 phase 3, #1163) ----------------------
//
// Every case above runs again over a pool. Then: that the DER of an old file and a bundle's
// base64 are taken from the pool (no HEAP_BULK request fell back, and the same calls with the pool
// full count their fallbacks), with the same file made either way.

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give but about `left` bytes, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool_but(size_t left) {
    for (int i = 0; i < 64 && psheap_largest_free() > left; i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free() - left);
    CHECK(psheap_largest_free() <= left);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

// Root B as a PEM file, in the pool as certstore.c reads it; then root A appended.
static size_t append_pem_old(void) {
    char pem[4096];
    size_t pn = certchain_pem(root_b.der, root_b.len, pem, sizeof(pem));
    uint8_t *old = heap_alloc_in(HEAP_CERTS, HEAP_BULK, pn);
    if (!old)
        old = heap_alloc(HEAP_CERTS, pn);
    memcpy(old, pem, pn);
    const char *why = NULL;
    size_t n = certchain_append(old, pn, root_a.der, root_a.len, "Root A", file_out,
                                sizeof(file_out), &why);
    heap_release(HEAP_CERTS, old);
    const cert_t *want[] = {&root_b, &root_a};
    CHECK(holds(file_out, n, want, 2));
    return n;
}

TEST(the_der_and_base64_are_in_the_pool) {
    size_t fb = heap_bulk_fallbacks();
    CHECK(append_pem_old() > 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used_in(HEAP_CERTS, HEAP_POOL_PSRAM), 0);
}

TEST(a_full_pool_sends_the_der_and_base64_to_sram) {
    fill_pool_but(0);
    size_t fb = heap_bulk_fallbacks();
    CHECK(append_pem_old() > 0);
    // The old file's copy here; the DER and the base64 for the old file and for the check of the
    // new one (certchain_append(), check_result()); the base64 for holds()'s own parse.
    CHECK_EQ(heap_bulk_fallbacks(), fb + 6);
    drain();
}
#endif

int main(void) {
    wolfSSL_Init();
#ifdef SOS_CERTS_PSRAM
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
#endif
    load_all();
    RUN(info_root);
    RUN(info_aia);
    RUN(info_cross_signed_is_not_self_signed);
    RUN(info_tampered_root_is_not_self_signed);
    RUN(info_fingerprint);
    RUN(info_garbage);
    RUN(link_good);
    RUN(link_wrong_issuer);
    RUN(link_issuer_not_a_ca);
    RUN(link_bad_signature);
    RUN(link_expired);
    RUN(link_pathlen);
    RUN(pem_matches_openssl_layout);
    RUN(pem_lengths);
    RUN(comment_sanitized);
    RUN(append_to_nothing);
    RUN(append_to_pem_keeps_bytes);
    RUN(append_to_der_converts);
    RUN(append_refusals);
    RUN(append_full_file);
    RUN(append_comment_cannot_inject);
    RUN(extra_root_stays_in_its_context);
    RUN(extra_root_bad);
    RUN(extra_root_clock_not_set);
#if TLS_BUILTIN_ROOTS
    RUN(builtin_root_expired);
    RUN(builtin_roots_all_expired);
    RUN(builtin_roots_expired_load_relaxed);
    RUN(builtin_roots_out_of_memory);
#else
    RUN(no_roots_trust_nothing);
#endif
    RUN(root_error_text);
    RUN(weak_keys_refused);
    RUN(roots_load_without_a_signature_check);
    RUN(info_name_with_a_slash);
    RUN(serial_zero);
    RUN(append_to_der_with_the_computed_cap);
    RUN(cert_dates);
#ifdef SOS_CERTS_PSRAM
    RUN(the_der_and_base64_are_in_the_pool);
    RUN(a_full_pool_sends_the_der_and_base64_to_sram);
#endif
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
