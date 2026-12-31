// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The per-certificate yield of the TLS handshake (#219, WOLFSSL_ASYNC_CERT_YIELD in
// config/user_settings.h): with the firmware's wolfSSL settings (tests/wolfssh_host), a client
// handshake against an OpenSSL server over memory (tls_yield_server.c). wolfSSL_connect()
// must return WC_PENDING_E once after each chain certificate and once after the leaf, and
// calling it again must carry on, as src/tls/tls.c does; what is accepted and refused must be as
// before (a good chain, an unknown root, a bad signature, a wrong name).
//
// The chain has letsencrypt.org's shape, made fresh for each run: an RSA root signs a P-384
// intermediate, which signs a second P-384 intermediate, which signs the P-256 leaf.
//
// Cross-signed chains (WOLFSSL_ALT_CERT_CHAINS, docs/design/tls-roots-add.md §4.2.1): a CA
// certificate that nothing trusted verifies is skipped instead of failing the handshake, and
// never trusted. The cross_* tests show both halves: a chain with a cross-signed root on top
// verifies with either root, and a leaf whose only path goes through an unverifiable CA is
// still refused.
//
// The TLS versions (src/tls/tls_versions.c, #1326): the client is the firmware's, TLS 1.3 with
// TLS 1.2 for a server that has no 1.3. Such a server is reached, with the same yields and
// verdicts; one with both gets 1.3; one older than 1.2, one without the extended master
// secret and a forged downgrade are refused; the connection that must stay on TLS 1.3
// (NTS-KE) refuses a TLS 1.2 server. The two hellos are read and held to what
// config/user_settings.h says of them.
//
// The words for a failed handshake (src/tls/tls_errtext.c): what each of those refusals says,
// instead of "a fatal TLS alert", which read as a trust problem.

#include <stdbool.h>
#include <stdio.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include "test.h"
#include "net/http.h"
#include "tls/certstore.h"
#include "tls/tls_errtext.h"
#include "tls/tls_versions.h"
#include "tls_yield_server.h"

// What the next handshakes are made with. tls13_only: the client of a connection that must not
// go below TLS 1.3 (tls_opts_t.tls13_only), else the one every other connection has.
// forge_downgrade: someone in the middle writes TLS 1.3's downgrade mark into the ServerHello's
// random, which is what a real TLS 1.3 server leaves there when it is talked down to 1.2
// (RFC 8446, section 4.1.3).
// forge_version: the ServerHello's version is rewritten to this (0x0302: TLS 1.1).
// forge_groups: the hello reaches the server offering P-384 ahead of P-256, so a TLS 1.2 server
// answers with a curve this client never offered.
static bool client_tls13_only;
static bool forge_downgrade;
static unsigned forge_version;
static bool forge_groups;

static size_t taken;                // bytes the client has had from the server
static unsigned char hello[1024];   // the client's first write: its ClientHello record
static size_t hello_len;
static unsigned writes;

static int client_recv(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    int n = yield_server_take(ctx, buf, sz);
    if (n <= 0)
        return WOLFSSL_CBIO_ERR_WANT_READ;
    // The random's last 8 bytes: after the record's header (5), the handshake's (4), the
    // version (2) and 24 bytes of random.
    static const unsigned char mark[8] = {'D', 'O', 'W', 'N', 'G', 'R', 'D', 0x01};
    for (int i = 0; forge_downgrade && i < n; i++)
        if (taken + (size_t)i >= 35 && taken + (size_t)i < 43)
            buf[i] = (char)mark[taken + (size_t)i - 35];
    for (int i = 0; forge_version && i < n; i++) {      // the version: bytes 9 and 10
        if (taken + (size_t)i == 9)
            buf[i] = (char)(forge_version >> 8);
        if (taken + (size_t)i == 10)
            buf[i] = (char)(forge_version & 0xff);
    }
    taken += (size_t)n;
    return n;
}

static int client_send(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    if (writes++ == 0 && (size_t)sz <= sizeof(hello)) {
        memcpy(hello, buf, (size_t)sz);
        hello_len = (size_t)sz;
        // supported_groups as this client sends it (X25519, P-256), made P-384, P-256.
        static const unsigned char ours[] = {0, 10, 0, 6, 0, 4, 0, 0x1d, 0, 0x17};
        static unsigned char forged[sizeof(hello)];
        memcpy(forged, buf, (size_t)sz);
        bool found = false;
        for (size_t i = 0; forge_groups && i + sizeof(ours) <= (size_t)sz; i++)
            if (!memcmp(forged + i, ours, sizeof(ours))) {
                forged[i + 7] = 0x18;
                found = true;
            }
        if (forge_groups) {
            CHECK(found);
            return yield_server_give(ctx, (const char *)forged, sz);
        }
    }
    return yield_server_give(ctx, buf, sz);
}

typedef struct {
    bool done;          // the handshake succeeded
    int err;            // else wolfSSL's error
    int alert;          // and the fatal alert the server sent, or -1 (tls.c's wolf_error())
    int version;        // the version agreed: WOLFSSL_TLSV1_3 or WOLFSSL_TLSV1_2
    unsigned yields;    // WC_PENDING_E returns
    unsigned max_run;   // most yields in a row, with nothing new from the server between them
} result_t;

// The server sends chain[0..n), leaf first (tamper: chain[1]'s signature broken); the client
// trusts `anchor` and checks the name `host`.
// stop_after: give up after that many yields (tls_close() in the middle of a handshake); 0: no.
static result_t handshake_ex(const yield_cert_t *chain, int n, bool tamper, yield_cert_t anchor,
                             const char *host, unsigned stop_after) {
    result_t res = {.done = false, .alert = -1};
    yield_server_t *srv = yield_server_new(chain, n, tamper);

    taken = hello_len = writes = 0;
    WOLFSSL_CTX *ctx = tls_versions_ctx_new(client_tls13_only);    // as tls.c's setup_session()
    CHECK(ctx != NULL);
    static unsigned char der[4096];
    int der_len = yield_cert_der(anchor, der, sizeof(der));
    CHECK_EQ(wolfSSL_CTX_load_verify_buffer(ctx, der, der_len, WOLFSSL_FILETYPE_ASN1),
             WOLFSSL_SUCCESS);
    wolfSSL_CTX_set_verify(ctx, WOLFSSL_VERIFY_PEER, NULL);
    wolfSSL_CTX_SetIORecv(ctx, client_recv);
    wolfSSL_CTX_SetIOSend(ctx, client_send);
    WOLFSSL *ssl = wolfSSL_new(ctx);
    wolfSSL_SetIOReadCtx(ssl, srv);
    wolfSSL_SetIOWriteCtx(ssl, srv);
    int groups[] = {WOLFSSL_ECC_X25519, WOLFSSL_ECC_SECP256R1};     // tls.c's
    CHECK_EQ(wolfSSL_set_groups(ssl, groups, 2), WOLFSSL_SUCCESS);
    CHECK_EQ(wolfSSL_UseKeyShare(ssl, WOLFSSL_ECC_X25519), WOLFSSL_SUCCESS);
    CHECK_EQ(wolfSSL_UseSNI(ssl, WOLFSSL_SNI_HOST_NAME, host, (word16)strlen(host)),
             WOLFSSL_SUCCESS);
    CHECK_EQ(wolfSSL_check_domain_name(ssl, host), WOLFSSL_SUCCESS);

    unsigned run = 0;
    for (int i = 0; i < 100; i++) {
        int r = wolfSSL_connect(ssl);
        if (r == WOLFSSL_SUCCESS) {
            res.done = true;
            break;
        }
        int err = wolfSSL_get_error(ssl, r);
        if (err == WC_PENDING_E) {          // a yield: call again, as tls.c does next pass
            res.yields++;
            if (++run > res.max_run)
                res.max_run = run;
            if (res.yields == stop_after)
                break;
            continue;
        }
        run = 0;
        if (err != WOLFSSL_ERROR_WANT_READ) {
            res.err = err;
            WOLFSSL_ALERT_HISTORY seen;
            if (err == FATAL_ERROR && wolfSSL_get_alert_history(ssl, &seen) == WOLFSSL_SUCCESS)
                res.alert = seen.last_rx.code;
            break;
        }
        yield_server_step(srv);             // the server's turn
    }
    if (res.done) {                         // and the connection works
        res.version = wolfSSL_GetVersion(ssl);
        yield_server_step(srv);
        CHECK_EQ(yield_server_send(srv, "ping"), 4);
        char buf[8] = {0};
        int r = 0;
        for (int i = 0; i < 10 && r <= 0; i++)
            r = wolfSSL_read(ssl, buf, sizeof(buf));
        CHECK_EQ(r, 4);
        CHECK(!memcmp(buf, "ping", 4));
    }
    wolfSSL_free(ssl);
    wolfSSL_CTX_free(ctx);
    yield_server_free(srv);
    return res;
}

static result_t handshake(const yield_cert_t *chain, int n, bool tamper, yield_cert_t anchor,
                          const char *host) {
    return handshake_ex(chain, n, tamper, anchor, host, 0);
}

static const yield_cert_t full[] = {Y_LEAF, Y_INTER2, Y_INTER1};

TEST(good_chain_yields_per_certificate) {
    result_t r = handshake(full, 3, false, Y_ROOT, YIELD_HOST);
    CHECK(r.done);
    CHECK_EQ(r.err, 0);
    CHECK_EQ(r.yields, 3);      // after each of the two intermediates, and after the leaf
    CHECK_EQ(r.max_run, 3);     // all within the server's one flight
}

TEST(shorter_chain_yields_less) {
    const yield_cert_t chain[] = {Y_LEAF, Y_INTER2};
    result_t r = handshake(chain, 2, false, Y_INTER1, YIELD_HOST);    // trusting intermediate 1
    CHECK(r.done);
    CHECK_EQ(r.yields, 2);
}

TEST(unknown_root_is_refused) {
    result_t r = handshake(full, 3, false, Y_ROOT_OTHER, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_NO_SIGNER_E);
}

TEST(bad_signature_is_refused) {
    result_t r = handshake(full, 3, true, Y_ROOT, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_SIG_CONFIRM_E);
}

TEST(wrong_name_is_refused) {
    result_t r = handshake(full, 3, false, Y_ROOT, "other.sos.example");
    CHECK(!r.done);
    CHECK_EQ(r.err, DOMAIN_NAME_MISMATCH);
}

static const char *words(int err, int alert, bool tls13_only) {
    static char out[TLS_ERROR_MAX];
    tls_error_format(out, sizeof(out), "TLS handshake", err, alert, true, tls13_only);
    return out;
}

static result_t handshake_with(yield_versions_t server, bool no_ems) {
    CHECK(yield_server_versions(server, no_ems));
    result_t r = handshake(full, 3, false, Y_ROOT, YIELD_HOST);
    yield_server_versions(Y_V13, false);
    return r;
}

// A server without TLS 1.3 (cdn.kernel.org) is reached over TLS 1.2, and its certificates are
// verified with the same yields.
TEST(server_without_tls13_gets_tls12) {
    result_t r = handshake_with(Y_V12, false);
    CHECK(r.done);
    CHECK_EQ(r.version, WOLFSSL_TLSV1_2);
    CHECK_EQ(r.yields, 3);
    CHECK(yield_server_versions(Y_V12, false));
    result_t bad = handshake(full, 3, false, Y_ROOT_OTHER, YIELD_HOST);     // and the verdicts
    CHECK_EQ(bad.err, ASN_NO_SIGNER_E);
    bad = handshake(full, 3, true, Y_ROOT, YIELD_HOST);
    CHECK_EQ(bad.err, ASN_SIG_CONFIRM_E);
    bad = handshake(full, 3, false, Y_ROOT, "other.sos.example");
    CHECK_EQ(bad.err, DOMAIN_NAME_MISMATCH);
    yield_server_versions(Y_V13, false);
}

// A server with both gets TLS 1.3, as one with 1.3 alone does.
TEST(server_with_both_gets_tls13) {
    result_t r = handshake_with(Y_V12_13, false);
    CHECK(r.done);
    CHECK_EQ(r.version, WOLFSSL_TLSV1_3);
    r = handshake_with(Y_V13, false);
    CHECK(r.done);
    CHECK_EQ(r.version, WOLFSSL_TLSV1_3);
}

// The connection that must not go below TLS 1.3 (NTS-KE) is refused by a server without it:
// the server ends the handshake with the alert protocol_version before any certificate. With a
// server that has 1.3 it works as any other.
TEST(tls13_only_refuses_tls12) {
    client_tls13_only = true;
    result_t r = handshake_with(Y_V12, false);
    result_t both = handshake_with(Y_V12_13, false);
    client_tls13_only = false;
    CHECK(!r.done);
    CHECK_EQ(r.err, FATAL_ERROR);
    CHECK_EQ(r.alert, wolfssl_alert_protocol_version);
    CHECK(!strcmp(words(r.err, r.alert, true), "TLS handshake: the server doesn't accept TLS "
                                               "1.3, which this connection requires (-313)"));
    CHECK(both.done);
    CHECK_EQ(both.version, WOLFSSL_TLSV1_3);
}

// A server older than TLS 1.2 has nothing SOS offers.
TEST(server_older_than_tls12_is_refused) {
    if (!yield_server_versions(Y_V11, false)) {
        printf("  (skipped: this OpenSSL has no TLS 1.1)\n");
        return;
    }
    result_t r = handshake_with(Y_V11, false);
    CHECK(!r.done);
    CHECK_EQ(r.err, FATAL_ERROR);
    CHECK_EQ(r.alert, wolfssl_alert_protocol_version);
    CHECK(!strcmp(words(r.err, r.alert, false),
                  "TLS handshake: the server accepts neither TLS 1.3 nor TLS 1.2 (-313)"));
}

// TLS 1.2 without the extended master secret is refused (RFC 7627, section 5.2).
TEST(tls12_without_extended_master_secret_is_refused) {
    result_t r = handshake_with(Y_V12, true);
    CHECK(!r.done);
    CHECK_EQ(r.err, EXT_MASTER_SECRET_NEEDED_E);
    CHECK(!strcmp(words(r.err, r.alert, false), "TLS handshake: the server's TLS 1.2 lacks the "
                                                "extended master secret (RFC 7627) (-414)"));
}

// Someone in the middle answers for a server that has TLS 1.3 as if it had only 1.2: the mark
// the server left in its random gives it away, and the handshake ends before any certificate.
TEST(downgrade_to_tls12_is_refused) {
    forge_downgrade = true;
    result_t r = handshake_with(Y_V12, false);
    forge_downgrade = false;
    CHECK(!r.done);
    CHECK_EQ(r.err, VERSION_ERROR);
    CHECK_EQ(r.yields, 0);
    CHECK(!strcmp(words(r.err, r.alert, false), "TLS handshake: the server's TLS version was "
                                                "refused (older than 1.2, or a downgrade) (-326)"));
}

// The same refusals when it is the client that must make them: a ServerHello that claims TLS
// 1.1 (whatever the server's own rules), and a TLS 1.2 server whose key exchange is on a curve
// the client never offered (P-384; wolfssl-internal-tls12-curve.patch), refused before any work
// on that curve.
TEST(serverhello_of_tls11_is_refused) {
    forge_version = 0x0302;
    result_t r = handshake_with(Y_V12, false);
    forge_version = 0;
    CHECK(!r.done);
    CHECK_EQ(r.err, VERSION_ERROR);
    CHECK_EQ(r.yields, 0);
}

TEST(tls12_curve_not_offered_is_refused) {
    forge_groups = true;
    result_t r = handshake_with(Y_V12, false);
    forge_groups = false;
    CHECK(!r.done);
    CHECK_EQ(r.err, ECC_CURVE_ERROR);
    CHECK(!strcmp(words(r.err, r.alert, false), "TLS handshake: no cipher suite or key exchange "
                                                "group in common with the server (-351)"));
}

// --- what the ClientHello offers (config/user_settings.h, tls_versions.h)

static unsigned be16(const unsigned char *p) {
    return (unsigned)p[0] << 8 | p[1];
}

// The hello's cipher suites as "1301 1302 ..." and one extension's body. False: not a hello.
typedef struct {
    char suites[256];
    const unsigned char *ext[64];   // by position
    unsigned ext_type[64], ext_len[64], n_ext;
} hello_t;

static bool hello_parse(hello_t *h) {
    memset(h, 0, sizeof(*h));
    const unsigned char *p = hello, *end = hello + hello_len;
    if (hello_len < 5 + 4 + 2 + 32 + 1 || p[0] != 22 || p[5] != 1 || be16(p + 9) != 0x0303)
        return false;               // a handshake record, a ClientHello, legacy version 1.2
    p += 5 + 4 + 2 + 32;
    p += 1 + p[0];                  // session id
    unsigned n = be16(p);
    p += 2;
    for (unsigned i = 0; i < n; i += 2)
        snprintf(h->suites + strlen(h->suites), sizeof(h->suites) - strlen(h->suites), "%s%04x",
                 i ? " " : "", be16(p + i));
    p += n;
    p += 1 + p[0];                  // compression
    const unsigned char *ext_end = p + 2 + be16(p);
    if (ext_end != end)
        return false;
    for (p += 2; p + 4 <= ext_end && h->n_ext < 64; p += 4 + be16(p + 2)) {
        h->ext_type[h->n_ext] = be16(p);
        h->ext_len[h->n_ext] = be16(p + 2);
        h->ext[h->n_ext++] = p + 4;
    }
    return p == ext_end;
}

// The extensions' numbers in the order sent: "43 13 ...".
static const char *hello_exts(const hello_t *h) {
    static char out[128];
    out[0] = 0;
    for (unsigned i = 0; i < h->n_ext; i++)
        snprintf(out + strlen(out), sizeof(out) - strlen(out), "%s%u", i ? " " : "",
                 h->ext_type[i]);
    return out;
}

// An extension's body as hex after `skip` bytes of length prefix; NULL: not in the hello.
static const char *hello_ext(const hello_t *h, unsigned type, unsigned skip) {
    static char out[4][256];
    static unsigned turn;
    char *o = out[turn++ % 4];
    for (unsigned i = 0; i < h->n_ext; i++)
        if (h->ext_type[i] == type) {
            o[0] = 0;
            for (unsigned k = skip; k < h->ext_len[i] && strlen(o) + 3 < sizeof(out[0]); k++)
                snprintf(o + strlen(o), 3, "%02x", h->ext[i][k]);
            return o;
        }
    return NULL;
}

// The hello of every connection but NTS-KE's. Exact lists: a change of the build's settings
// that changes the offer shows here and is looked at.
TEST(hello_offers_tls13_and_modern_tls12) {
    result_t r = handshake_with(Y_V12_13, false);
    CHECK(r.done);
    hello_t h;
    CHECK(hello_parse(&h));
    // TLS 1.3's three (AES-256-GCM first), then TLS 1.2's: ECDHE with AES-GCM or
    // ChaCha20-Poly1305 and nothing else. No CBC, no RSA key exchange, no finite-field
    // Diffie-Hellman, and not the ChaCha20 suites of before RFC 7905 (cc13, cc14).
    CHECK(!strcmp(h.suites, "1302 1301 1303 c02c c02b c030 c02f cca9 cca8"));
    const char *versions = hello_ext(&h, 43, 1);
    CHECK(versions && !strcmp(versions, "03040303"));                   // 1.3, 1.2
    const char *groups = hello_ext(&h, 10, 2);
    CHECK(groups && !strcmp(groups, "001d0017"));                       // X25519, P-256
    // Signature algorithms: ECDSA, RSA-PSS (both key kinds) and RSA PKCS #1 with SHA-512, 384,
    // 256, and Ed25519 (0807). No SHA-1 (0201, 0203), no SHA-224 (03xx), no MD5.
    const char *sigs = hello_ext(&h, 13, 2);
    CHECK(sigs && !strcmp(sigs, "06030503040308070806080b0805080a08040809060105010401"));
    for (size_t i = 0; sigs && i + 4 <= strlen(sigs); i += 4) {
        CHECK(strncmp(sigs + i, "02", 2) != 0);     // hash 2: SHA-1
        CHECK(strncmp(sigs + i, "03", 2) != 0);     // hash 3: SHA-224
        CHECK(strncmp(sigs + i, "01", 2) != 0);     // hash 1: MD5
    }
    // supported_versions, signature_algorithms, ec_point_formats, server_name, key_share,
    // supported_groups, renegotiation_info (65281; RFC 5746), extended_master_secret (23;
    // RFC 7627). No session ticket, no heartbeat, no compression (a ClientHello has only null).
    CHECK(!strcmp(hello_exts(&h), "43 13 11 0 51 10 65281 23"));
    const char *reneg = hello_ext(&h, 0xff01, 0);   // empty: a first handshake
    CHECK(reneg && !strcmp(reneg, "00"));
    const char *points = hello_ext(&h, 11, 0);      // one format, uncompressed (RFC 9325, 4.2.1)
    CHECK(points && !strcmp(points, "0100"));
}

// NTS-KE's hello: TLS 1.3 and nothing a TLS 1.2 server could take up.
TEST(hello_of_tls13_only) {
    client_tls13_only = true;
    result_t r = handshake_with(Y_V12_13, false);
    client_tls13_only = false;
    CHECK(r.done);
    hello_t h;
    CHECK(hello_parse(&h));
    CHECK(!strcmp(h.suites, "1302 1301 1303"));
    const char *versions = hello_ext(&h, 43, 1);
    CHECK(versions && !strcmp(versions, "0304"));
    const char *sigs = hello_ext(&h, 13, 2);
    CHECK(sigs && !strcmp(sigs, "06030503040308070806080b0805080a08040809060105010401"));
    CHECK(!strcmp(hello_exts(&h), "43 13 0 51 10 65281"));
}

// The other words: an alert with words of its own, one without (its number), a fatal error
// with no alert known, an error with no words. Each fits the connection's error buffer with
// the longest prefix a handshake gives it, for either kind of connection.
TEST(a_certificates_name_is_one_line) {
    char out[12];
    tls_name_text(out, sizeof(out), "Caf\xc3\xa9 R11", 9);
    CHECK(!strcmp(out, "Caf\xc3\xa9 R11"));
    tls_name_text(out, sizeof(out), "a\nb\tc\x1b[m\x7f", 9);
    CHECK(!strcmp(out, "a b c.[m."));
    tls_name_text(out, sizeof(out), "a\xc2\x9b" "b\xe2\x80\xae" "c", 8);
    CHECK(!strcmp(out, "a.b.c"));
    tls_name_text(out, sizeof(out), "0123456789abcdef", 16);        // cut to fit
    CHECK(!strcmp(out, "0123456789a"));
    tls_name_text(out, sizeof(out), "ab\0cd", 5);                   // up to a NUL
    CHECK(!strcmp(out, "ab"));
    tls_name_text(out, sizeof(out), "", 0);
    CHECK(!out[0]);
}

TEST(error_words) {
    CHECK(!strcmp(words(FATAL_ERROR, handshake_failure, false),
                  "TLS handshake: the server found no cipher suite, group or signature in common "
                  "with SOS (-313)"));
    CHECK(!strcmp(words(FATAL_ERROR, unrecognized_name, false),
                  "TLS handshake: the server has no site of this host name (-313)"));
    CHECK(!strcmp(words(FATAL_ERROR, internal_error, false),
                  "TLS handshake: the server sent a fatal TLS alert, number 80 (-313)"));
    CHECK(!strcmp(words(FATAL_ERROR, -1, false),
                  "TLS handshake: the server sent a fatal TLS alert (-313)"));
    CHECK(!strcmp(words(VERSION_ERROR, -1, true), "TLS handshake: the server doesn't accept TLS "
                                                  "1.3, which this connection requires (-326)"));
    CHECK(!strcmp(words(SECURE_RENEGOTIATION_E, -1, false),
                  "TLS handshake: the server's TLS 1.2 lacks renegotiation protection (RFC 5746) "
                  "(-388)"));
    CHECK(!strcmp(words(ASN_NO_SIGNER_E, protocol_version, false),  // an alert only counts for
                  "TLS handshake: the server's certificate isn't signed by a root this firmware "
                  "trusts (-188)"));                                // FATAL_ERROR
    // The longest reason still leaves the text whole where http.c keeps it.
    char list[TLS_ERROR_MAX], reason[CERTSTORE_UNUSED_MAX + 1];
    memset(reason, 'r', sizeof(reason) - 1);
    reason[sizeof(reason) - 1] = '\0';
    tls_error_roots_unused(list, sizeof(list), "TLS handshake", ASN_NO_SIGNER_E, reason);
    CHECK(strlen(list) < HTTP_ERROR_MAX);
    tls_error_roots_unused(list, sizeof(list), "TLS handshake", ASN_NO_SIGNER_E, "no SD card");
    CHECK(!strcmp(list, "TLS handshake: the approved root list wasn't used (no SD card); see 'tls "
                        "roots' (-188)"));
    CHECK(!strcmp(words(-999, -1, false), "TLS handshake failed: wolfSSL error -999"));
    // A greeting or reply that isn't TLS, where the ServerHello should be (a STARTTLS port).
    CHECK(!strcmp(words(UNKNOWN_RECORD_TYPE, -1, false), "TLS handshake: the server's answer "
                  "isn't TLS (a STARTTLS or plain-text port?) (-311)"));
    CHECK(!strcmp(words(LENGTH_ERROR, -1, false), "TLS handshake: the server's answer isn't TLS "
                                                  "(a STARTTLS or plain-text port?) (-341)"));
    // After the handshake an alert has no words of its own (a server that asked to
    // renegotiate and gave up sends handshake_failure), and those two stay numbers.
    char later[TLS_ERROR_MAX];
    tls_error_format(later, sizeof(later), "TLS read", FATAL_ERROR, handshake_failure, false,
                     false);
    CHECK(!strcmp(later, "TLS read: the server sent a fatal TLS alert, number 40 (-313)"));
    tls_error_format(later, sizeof(later), "TLS read", LENGTH_ERROR, -1, false, false);
    CHECK(!strcmp(later, "TLS read failed: wolfSSL error -341"));
    static const int errs[] = {ASN_NO_SIGNER_E, ASN_AFTER_DATE_E, ASN_BEFORE_DATE_E,
                               DOMAIN_NAME_MISMATCH, ASN_SIG_CONFIRM_E, VERIFY_CERT_ERROR,
                               RSA_KEY_SIZE_E, ECC_KEY_SIZE_E, ASN_SELF_SIGNED_E, FATAL_ERROR,
                               SOCKET_ERROR_E, SOCKET_PEER_CLOSED_E, VERSION_ERROR,
                               UNSUPPORTED_PROTO_VERSION, EXT_MASTER_SECRET_NEEDED_E,
                               SECURE_RENEGOTIATION_E, MATCH_SUITE_ERROR, ECC_CURVE_ERROR,
                               UNKNOWN_RECORD_TYPE, LENGTH_ERROR, MEMORY_E};
    char big[256];
    for (unsigned i = 0; i < sizeof(errs) / sizeof(errs[0]); i++)
        for (int alert = -1; alert <= 121; alert++)
            for (int only13 = 0; only13 < 2; only13++) {
                tls_error_format(big, sizeof(big), "TLS handshake", errs[i], alert, true,
                                 only13);
                CHECK(strlen(big) < 96);        // what certadd.c keeps of it
                CHECK(!strstr(big, "wolfSSL error"));
            }
}

// The server sends the root cross-signed by an old root on top (imap.gmail.com's shape); the
// client trusts only the root's self-signed twin. The copy is skipped, the chain verifies.
static const yield_cert_t crossed[] = {Y_LEAF, Y_INTER2, Y_INTER1, Y_CROSS};

TEST(cross_signed_top_verifies_with_the_twin) {
    result_t r = handshake(crossed, 4, false, Y_ROOT, YIELD_HOST);
    CHECK(r.done);
    CHECK_EQ(r.err, 0);
}

// ...and with the old root, as a client that only knows that one would.
TEST(cross_signed_top_verifies_with_the_old_root) {
    result_t r = handshake(crossed, 4, false, Y_OLD, YIELD_HOST);
    CHECK(r.done);
    CHECK_EQ(r.err, 0);
}

// ...and with neither root trusted, it's refused.
TEST(cross_signed_top_untrusted_is_refused) {
    result_t r = handshake(crossed, 4, false, Y_ROOT_OTHER, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_NO_SIGNER_E);
}

// A leaf whose only path goes through a CA nothing trusted signs (named like intermediate 2,
// issued by a root that isn't trusted), sent next to a good intermediate 1: skipping the
// unverifiable CA must not let the leaf through.
TEST(cross_leaf_through_unverifiable_ca_is_refused) {
    const yield_cert_t chain[] = {Y_LEAF_IMP, Y_IMP, Y_INTER1};
    result_t r = handshake(chain, 3, false, Y_ROOT, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_NO_SIGNER_E);
    // The same with the impostor alone, and with the real root and the impostor's root's twin
    // both missing from it: the leaf still has no trusted path.
    const yield_cert_t alone[] = {Y_LEAF_IMP, Y_IMP};
    r = handshake(alone, 2, false, Y_ROOT, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_NO_SIGNER_E);
}

// Freed between two certificates (tls_close() during the handshake): no leak, no fault (ASan).
// #1145: a root with serial number 0 (Go Daddy's and Starfield's G2 roots). A server may send
// its root with the chain: wolfSSL parses every certificate sent before it looks for a trusted
// one, and without WOLFSSL_ASN_ALLOW_0_SERIAL it gave the handshake up there (ASN_PARSE_E),
// though the same root loaded as a trust anchor.
TEST(serial_zero_root_in_the_chain) {
    const yield_cert_t with_root[] = {Y_ZLEAF, Y_ZROOT};
    result_t r = handshake(with_root, 2, false, Y_ZROOT, YIELD_HOST);
    CHECK(r.done);
    CHECK_EQ(r.err, 0);
    const yield_cert_t leaf_only[] = {Y_ZLEAF};
    r = handshake(leaf_only, 1, false, Y_ZROOT, YIELD_HOST);
    CHECK(r.done);
    // A leaf whose own serial is 0 is taken too.
    const yield_cert_t zero_leaf[] = {Y_ZLEAF0, Y_ZROOT};
    r = handshake(zero_leaf, 2, false, Y_ZROOT, YIELD_HOST);
    CHECK(r.done);
    CHECK_EQ(r.err, 0);
    // Everything else about the chain is checked as before: the root must be trusted, the
    // name must match.
    r = handshake(with_root, 2, false, Y_ROOT, YIELD_HOST);
    CHECK(!r.done);
    CHECK_EQ(r.err, ASN_NO_SIGNER_E);
    r = handshake(zero_leaf, 2, false, Y_ZROOT, "other.sos.example");
    CHECK(!r.done);
    CHECK_EQ(r.err, DOMAIN_NAME_MISMATCH);
}

TEST(freed_after_a_yield) {
    result_t r = handshake_ex(full, 3, false, Y_ROOT, YIELD_HOST, 1);
    CHECK(!r.done);
    CHECK_EQ(r.yields, 1);
}

int main(void) {
    wolfSSL_Init();
    yield_chain_make();
    RUN(good_chain_yields_per_certificate);
    RUN(shorter_chain_yields_less);
    RUN(unknown_root_is_refused);
    RUN(bad_signature_is_refused);
    RUN(wrong_name_is_refused);
    RUN(server_without_tls13_gets_tls12);
    RUN(server_with_both_gets_tls13);
    RUN(tls13_only_refuses_tls12);
    RUN(server_older_than_tls12_is_refused);
    RUN(tls12_without_extended_master_secret_is_refused);
    RUN(downgrade_to_tls12_is_refused);
    RUN(serverhello_of_tls11_is_refused);
    RUN(tls12_curve_not_offered_is_refused);
    RUN(hello_offers_tls13_and_modern_tls12);
    RUN(hello_of_tls13_only);
    RUN(error_words);
    RUN(a_certificates_name_is_one_line);
    RUN(freed_after_a_yield);
    RUN(serial_zero_root_in_the_chain);
    RUN(cross_signed_top_verifies_with_the_twin);
    RUN(cross_signed_top_verifies_with_the_old_root);
    RUN(cross_signed_top_untrusted_is_refused);
    RUN(cross_leaf_through_unverifiable_ca_is_refused);
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
