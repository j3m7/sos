// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The per-certificate yield of the TLS handshake (#219, WOLFSSL_ASYNC_CERT_YIELD in
// config/user_settings.h): with the firmware's wolfSSL settings (tests/wolfssh_host), a TLS 1.3
// client handshake against an OpenSSL server over memory (tls_yield_server.c). wolfSSL_connect()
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

#include <stdbool.h>
#include <stdio.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include "test.h"
#include "tls_yield_server.h"

static int client_recv(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    int n = yield_server_take(ctx, buf, sz);
    return n > 0 ? n : WOLFSSL_CBIO_ERR_WANT_READ;
}

static int client_send(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    return yield_server_give(ctx, buf, sz);
}

typedef struct {
    bool done;          // the handshake succeeded
    int err;            // else wolfSSL's error
    unsigned yields;    // WC_PENDING_E returns
    unsigned max_run;   // most yields in a row, with nothing new from the server between them
} result_t;

// The server sends chain[0..n), leaf first (tamper: chain[1]'s signature broken); the client
// trusts `anchor` and checks the name `host`.
// stop_after: give up after that many yields (tls_close() in the middle of a handshake); 0: no.
static result_t handshake_ex(const yield_cert_t *chain, int n, bool tamper, yield_cert_t anchor,
                             const char *host, unsigned stop_after) {
    result_t res = {.done = false};
    yield_server_t *srv = yield_server_new(chain, n, tamper);

    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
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
            break;
        }
        yield_server_step(srv);             // the server's turn
    }
    if (res.done) {                         // and the connection works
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
