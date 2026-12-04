// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TLS 1.3 KeyUpdate with the firmware's wolfSSL client (tests/wolfssh_host settings, patched as
// cmake/wolfssl_patch.cmake does) against an OpenSSL server over memory (tls_yield_server.c).
// RFC 8446 Section 4.6.3: an implementation that receives several KeyUpdates asking for one in
// return while it is silent answers them with a single KeyUpdate, sent before its next
// application data. Here the client's transport takes nothing (every send would block) while
// the server asks again and again: the client must keep one answer queued, not one per request,
// and once its transport takes data again both sides must carry on with the updated keys.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include "test.h"
#include "tls_yield_server.h"

static bool blocked;        // the client's transport takes nothing
static int offered_max;     // the most the client offered to send at once while blocked

static int client_recv(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    int n = yield_server_take(ctx, buf, sz);
    return n > 0 ? n : WOLFSSL_CBIO_ERR_WANT_READ;
}

// wolfSSL offers everything it has buffered at each try: sz is what it holds.
static int client_send(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    if (blocked) {
        if (sz > offered_max)
            offered_max = sz;
        return WOLFSSL_CBIO_ERR_WANT_WRITE;
    }
    return yield_server_give(ctx, buf, sz);
}

static const yield_cert_t chain[] = {Y_LEAF, Y_INTER2, Y_INTER1};

// A finished handshake: the client in *ssl, the server returned.
static yield_server_t *connected(WOLFSSL_CTX **ctx, WOLFSSL **ssl) {
    yield_server_t *srv = yield_server_new(chain, 3, false);
    *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    static unsigned char der[4096];
    int der_len = yield_cert_der(Y_ROOT, der, sizeof(der));
    CHECK_EQ(wolfSSL_CTX_load_verify_buffer(*ctx, der, der_len, WOLFSSL_FILETYPE_ASN1),
             WOLFSSL_SUCCESS);
    wolfSSL_CTX_set_verify(*ctx, WOLFSSL_VERIFY_PEER, NULL);
    wolfSSL_CTX_SetIORecv(*ctx, client_recv);
    wolfSSL_CTX_SetIOSend(*ctx, client_send);
    *ssl = wolfSSL_new(*ctx);
    wolfSSL_SetIOReadCtx(*ssl, srv);
    wolfSSL_SetIOWriteCtx(*ssl, srv);
    CHECK_EQ(wolfSSL_check_domain_name(*ssl, YIELD_HOST), WOLFSSL_SUCCESS);
    bool done = false;
    for (int i = 0; i < 100 && !done; i++) {
        int r = wolfSSL_connect(*ssl);
        if (r == WOLFSSL_SUCCESS) {
            done = true;
            break;
        }
        int err = wolfSSL_get_error(*ssl, r);
        if (err == WC_PENDING_E)            // the per-certificate yield: call again
            continue;
        CHECK_EQ(err, WOLFSSL_ERROR_WANT_READ);
        yield_server_step(srv);
    }
    CHECK(done);
    yield_server_step(srv);
    return srv;
}

// The client reads (nothing but KeyUpdates are there): no data, no error.
static void client_reads_nothing(WOLFSSL *ssl) {
    char buf[16];
    int r = wolfSSL_read(ssl, buf, sizeof(buf));
    CHECK(r <= 0);
    int err = wolfSSL_get_error(ssl, r);
    CHECK(err == WOLFSSL_ERROR_WANT_READ || err == WOLFSSL_ERROR_WANT_WRITE);
}

// Text from the client to the server and back, after the transport is open again.
static void both_ways(yield_server_t *srv, WOLFSSL *ssl) {
    int w = -1;
    for (int i = 0; i < 10 && w < 0; i++)
        w = wolfSSL_write(ssl, "pong", 4);
    CHECK_EQ(w, 4);
    char buf[16] = {0};
    CHECK_EQ(yield_server_recv(srv, buf, sizeof(buf)), 4);
    CHECK(!memcmp(buf, "pong", 4));
    CHECK_EQ(yield_server_send(srv, "ping"), 4);
    memset(buf, 0, sizeof(buf));
    int r = -1;
    for (int i = 0; i < 10 && r <= 0; i++)
        r = wolfSSL_read(ssl, buf, sizeof(buf));
    CHECK_EQ(r, 4);
    CHECK(!memcmp(buf, "ping", 4));
}

TEST(requests_while_the_client_cant_send_get_one_answer) {
    WOLFSSL_CTX *ctx;
    WOLFSSL *ssl;
    yield_server_t *srv = connected(&ctx, &ssl);

    blocked = true;
    offered_max = 0;
    CHECK(yield_server_key_update(srv));
    client_reads_nothing(ssl);
    int one = offered_max;                  // the first answer, queued
    CHECK(one > 0);
    for (int i = 0; i < 200; i++) {
        CHECK(yield_server_key_update(srv));
        client_reads_nothing(ssl);
    }
    CHECK_EQ(offered_max, one);             // still that one answer, not 201 of them

    blocked = false;
    both_ways(srv, ssl);
    wolfSSL_free(ssl);
    wolfSSL_CTX_free(ctx);
    yield_server_free(srv);
}

TEST(a_request_while_the_client_can_send_is_answered_at_once) {
    WOLFSSL_CTX *ctx;
    WOLFSSL *ssl;
    yield_server_t *srv = connected(&ctx, &ssl);
    for (int i = 0; i < 3; i++) {
        CHECK(yield_server_key_update(srv));
        client_reads_nothing(ssl);
        both_ways(srv, ssl);
    }
    wolfSSL_free(ssl);
    wolfSSL_CTX_free(ctx);
    yield_server_free(srv);
}

int main(void) {
    wolfSSL_Init();
    yield_chain_make();
    RUN(requests_while_the_client_cant_send_get_one_answer);
    RUN(a_request_while_the_client_can_send_is_answered_at_once);
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
