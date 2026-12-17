// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The host build of wolfSSH with the firmware's settings (tests/wolfssh_host, #296): a wolfSSH
// client and server in one process, joined by buffers in memory through wolfSSH's I/O
// callbacks, log in as on the board: an Ed25519 host key made the way src/ssh/hostkey.c makes
// it, public-key login with an Ed25519 user key checked the way src/ssh/sshd.c checks it, then
// the shell channel. That this works shows the build is usable for the SSH fuzz targets, which
// feed the server a client's bytes the same way. Also checked:
//   - the key exchange is the firmware's first choice, mlkem768x25519-sha256 (ML-KEM is on in
//     this build whatever the compiler: tests/wolfssh_host/user_settings.h);
//   - a key that isn't trusted is refused (by the server's callback; neither side logs in);
//   - the same seed gives the same bytes from the server, so a fuzz input can be replayed;
//   - an ECDH key exchange (ecdh-sha2-nistp256, which the server offers too) in which one of the
//     server's two key allocations fails ends that connection cleanly, whichever one it is.

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssh/ssh.h>
#include <wolfssh/keygen.h>
#include <wolfssh/error.h>

#include "seed.h"
#include "test.h"

// --- a connection in memory ----------------------------------------------------------------------

#define PIPE_SIZE (256 * 1024)

typedef struct {
    uint8_t *data;
    size_t len, read;
} pipe_t;

typedef struct {
    pipe_t *in, *out;
} end_t;

static int io_recv(WOLFSSH *ssh, void *buf, word32 sz, void *ctx) {
    (void)ssh;
    pipe_t *p = ((end_t *)ctx)->in;
    size_t left = p->len - p->read;
    if (!left)
        return WS_CBIO_ERR_WANT_READ;
    size_t n = sz < left ? sz : left;
    memcpy(buf, p->data + p->read, n);
    p->read += n;
    return (int)n;
}

static int io_send(WOLFSSH *ssh, void *buf, word32 sz, void *ctx) {
    (void)ssh;
    pipe_t *p = ((end_t *)ctx)->out;
    if (p->len + sz > PIPE_SIZE)
        return WS_CBIO_ERR_GENERAL;
    memcpy(p->data + p->len, buf, sz);
    p->len += sz;
    return (int)sz;
}

// --- keys ----------------------------------------------------------------------------------------

typedef struct {
    uint8_t der[256];
    word32 der_len;
    uint8_t blob[64];               // SSH wire format: string "ssh-ed25519", string key
    word32 blob_len;
} test_key_t;

static void put_u32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

// As src/ssh/hostkey.c makes the host key, and the public blob as src/ssh/sshd.c builds it.
static void make_key(test_key_t *k) {
    int n = wolfSSH_MakeEd25519Key(k->der, sizeof(k->der), WOLFSSH_ED25519KEY);
    CHECK(n > 0);
    k->der_len = (word32)n;
    ed25519_key key;
    word32 idx = 0;
    uint8_t pub[ED25519_PUB_KEY_SIZE];
    word32 pub_len = sizeof(pub);
    CHECK_EQ(wc_ed25519_init(&key), 0);
    CHECK_EQ(wc_Ed25519PrivateKeyDecode(k->der, &idx, &key, k->der_len), 0);
    CHECK_EQ(wc_ed25519_export_public(&key, pub, &pub_len), 0);
    wc_ed25519_free(&key);
    put_u32be(k->blob, 11);
    memcpy(k->blob + 4, "ssh-ed25519", 11);
    put_u32be(k->blob + 15, pub_len);
    memcpy(k->blob + 19, pub, pub_len);
    k->blob_len = 19 + pub_len;
}

static test_key_t host_key, user_key, other_key;
static const test_key_t *offered;        // what the client logs in with
static const test_key_t *trusted;        // what the server accepts
static int refused;                     // keys the server's callback turned down

static int client_auth(byte type, WS_UserAuthData *auth, void *ctx) {
    (void)ctx;
    if (type != WOLFSSH_USERAUTH_PUBLICKEY)
        return WOLFSSH_USERAUTH_FAILURE;
    auth->sf.publicKey.publicKeyType = (const byte *)"ssh-ed25519";
    auth->sf.publicKey.publicKeyTypeSz = 11;
    auth->sf.publicKey.publicKey = offered->blob;
    auth->sf.publicKey.publicKeySz = offered->blob_len;
    auth->sf.publicKey.privateKey = offered->der;
    auth->sf.publicKey.privateKeySz = offered->der_len;
    return WOLFSSH_USERAUTH_SUCCESS;
}

// As src/ssh/sshd.c auth_cb (through pico-sshd's user_auth_cb): public key only, a trusted key.
static int server_auth(byte type, WS_UserAuthData *auth, void *ctx) {
    (void)ctx;
    if (type != WOLFSSH_USERAUTH_PUBLICKEY || !auth->sf.publicKey.publicKey)
        return WOLFSSH_USERAUTH_FAILURE;
    if (auth->sf.publicKey.publicKeySz != trusted->blob_len ||
        memcmp(auth->sf.publicKey.publicKey, trusted->blob, trusted->blob_len)) {
        refused++;
        return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
    }
    return WOLFSSH_USERAUTH_SUCCESS;
}

// The client's known_hosts: the server must show the host key it was given.
static int client_host_key(const byte *key, word32 len, void *ctx) {
    (void)ctx;
    return len == host_key.blob_len && !memcmp(key, host_key.blob, len) ? 0 : -1;
}

static int server_auth_types(WOLFSSH *ssh, void *ctx) {
    (void)ssh; (void)ctx;
    return WOLFSSH_USERAUTH_PUBLICKEY;
}

// --- one login -----------------------------------------------------------------------------------

// --- allocations ---------------------------------------------------------------------------------

// While fail_ecc_at is set, the fail_ecc_at-th allocation the size of an ecc_key fails (from the
// first after it is set), and every block is filled with 0xCC first, so storage that is freed
// without being initialized holds garbage, not zeros, as the board's heap can.
static int fail_ecc_at, ecc_allocs;
static bool ecc_failed;

static void *fill_malloc(size_t n) {
    if (fail_ecc_at && n == sizeof(ecc_key) && ++ecc_allocs == fail_ecc_at) {
        ecc_failed = true;
        return NULL;
    }
    void *p = malloc(n);
    if (p && fail_ecc_at)
        memset(p, 0xCC, n);
    return p;
}

static void fill_free(void *p) {
    free(p);
}

static void *fill_realloc(void *p, size_t n) {
    return realloc(p, n);
}

typedef struct {
    int client, server;             // wolfSSH_connect() and wolfSSH_accept() results
    int server_error, client_error;
    char kex[64], curve[32];
    pipe_t to_client;               // everything the server sent (the caller frees .data)
} login_t;

static const char *client_kex;      // the client's key exchange list (NULL: wolfSSH's)

static login_t login(void) {
    login_t r = {0};
    pipe_t c2s = {malloc(PIPE_SIZE), 0, 0}, s2c = {malloc(PIPE_SIZE), 0, 0};
    CHECK(c2s.data && s2c.data);
    end_t client_end = {&s2c, &c2s}, server_end = {&c2s, &s2c};

    WOLFSSH_CTX *sctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    WOLFSSH_CTX *cctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_CLIENT, NULL);
    CHECK(sctx && cctx);
    CHECK_EQ(wolfSSH_CTX_UsePrivateKey_buffer(sctx, host_key.der, host_key.der_len,
                                              WOLFSSH_FORMAT_ASN1), WS_SUCCESS);
    wolfSSH_SetUserAuth(sctx, server_auth);
    wolfSSH_SetUserAuthTypes(sctx, server_auth_types);
    wolfSSH_SetUserAuth(cctx, client_auth);
    wolfSSH_CTX_SetPublicKeyCheck(cctx, client_host_key);
    wolfSSH_SetIORecv(sctx, io_recv);
    wolfSSH_SetIOSend(sctx, io_send);
    wolfSSH_SetIORecv(cctx, io_recv);
    wolfSSH_SetIOSend(cctx, io_send);

    WOLFSSH *server = wolfSSH_new(sctx), *client = wolfSSH_new(cctx);
    CHECK(server && client);
    wolfSSH_SetIOReadCtx(server, &server_end);
    wolfSSH_SetIOWriteCtx(server, &server_end);
    wolfSSH_SetIOReadCtx(client, &client_end);
    wolfSSH_SetIOWriteCtx(client, &client_end);
    CHECK_EQ(wolfSSH_SetUsername(client, "user"), WS_SUCCESS);
    if (client_kex)
        CHECK_EQ(wolfSSH_SetAlgoListKex(client, client_kex), WS_SUCCESS);

    r.client = r.server = WS_FATAL_ERROR;
    bool client_done = false, server_done = false;
    for (int round = 0; round < 200 && !(client_done && server_done); round++) {
        if (!client_done) {
            r.client = wolfSSH_connect(client);
            int e = wolfSSH_get_error(client);
            r.client_error = e;
            client_done = r.client == WS_SUCCESS || (e != WS_WANT_READ && e != WS_WANT_WRITE);
        }
        if (!server_done) {
            r.server = wolfSSH_accept(server);
            r.server_error = wolfSSH_get_error(server);
            server_done = r.server == WS_SUCCESS ||
                          (r.server_error != WS_WANT_READ && r.server_error != WS_WANT_WRITE);
        }
        if (server_done && r.server != WS_SUCCESS)
            break;
    }
    wolfSSH_GetText(server, WOLFSSH_TEXT_KEX_ALGO, r.kex, sizeof(r.kex));
    wolfSSH_GetText(server, WOLFSSH_TEXT_KEX_CURVE, r.curve, sizeof(r.curve));
    wolfSSH_free(client);
    wolfSSH_free(server);
    wolfSSH_CTX_free(cctx);
    wolfSSH_CTX_free(sctx);
    free(c2s.data);
    r.to_client = s2c;
    return r;
}

static void setup(void) {
    static bool made;
    if (made)
        return;
    wolfSSH_Init();
    make_key(&host_key);
    make_key(&user_key);
    make_key(&other_key);
    made = true;
}

// --- tests ---------------------------------------------------------------------------------------

TEST(a_trusted_key_logs_in_over_the_firmwares_key_exchange) {
    setup();
    offered = trusted = &user_key;
    login_t r = login();
    CHECK_EQ(r.client_error, WS_SUCCESS);
    CHECK_EQ(r.server, WS_SUCCESS);
    CHECK_EQ(r.client, WS_SUCCESS);
    CHECK(!strcmp(r.kex, "ECDH-CURVE25519-MLKEM768"));    // wolfSSH's name for mlkem768x25519-sha256
    free(r.to_client.data);
}

TEST(a_key_that_isnt_trusted_is_refused) {
    setup();
    offered = &other_key;
    trusted = &user_key;
    refused = 0;
    login_t r = login();
    CHECK(r.server != WS_SUCCESS);
    CHECK(r.client != WS_SUCCESS);
    CHECK(refused >= 1);                    // the server's callback saw the key and said no
    free(r.to_client.data);
}

// The server allocates two keys for an ECDH key exchange. When either allocation fails, the
// connection ends there: the other key, allocated but never set up, is freed as it is (ASan sees
// any write into or past it). Each ecc_key allocation of the login in turn fails, from the first,
// until one login runs through without reaching the n-th.
TEST(a_failed_ecdh_key_allocation_ends_the_login_cleanly) {
    setup();
    offered = trusted = &user_key;
    client_kex = "ecdh-sha2-nistp256";
    login_t ok = login();
    CHECK_EQ(ok.server, WS_SUCCESS);
    CHECK(!strcmp(ok.kex, "ECDH"));             // wolfSSH's name for the ECDH family
    CHECK(!strcmp(ok.curve, "nistp256"));
    free(ok.to_client.data);

    CHECK_EQ(wolfSSL_SetAllocators(fill_malloc, fill_free, fill_realloc), 0);
    int failed = 0, n;
    for (n = 1; n < 20; n++) {
        fail_ecc_at = n;
        ecc_allocs = 0;
        ecc_failed = false;
        login_t r = login();
        free(r.to_client.data);
        if (!ecc_failed) {
            CHECK_EQ(r.server, WS_SUCCESS);     // past the last one: a normal login
            break;
        }
        CHECK(r.server != WS_SUCCESS || r.client != WS_SUCCESS);
        failed++;
    }
    fail_ecc_at = 0;
    CHECK_EQ(wolfSSL_SetAllocators(malloc, free, realloc), 0);
    client_kex = NULL;
    CHECK(n < 20);
    CHECK(failed >= 2);                         // at least the server's two keys
}

TEST(the_same_seed_gives_the_same_server_bytes) {
    setup();
    offered = trusted = &user_key;
    wolfssh_host_seed_reset(0);
    login_t a = login();
    wolfssh_host_seed_reset(0);
    login_t b = login();
    CHECK_EQ(a.server, WS_SUCCESS);
    CHECK(a.to_client.len > 0);
    CHECK_EQ(a.to_client.len, b.to_client.len);
    CHECK(!memcmp(a.to_client.data, b.to_client.data, a.to_client.len));
    free(a.to_client.data);
    free(b.to_client.data);
}

// An SFTP path request with an empty path (RMDIR "", REMOVE "") resolves against the session's
// start path, which server.c sets to "/": the request reaches sftp_fs with "/" itself, whose
// effect on the card test_sftp_fs checks (the_root_is_no_entry_to_change, #296).
TEST(an_empty_sftp_path_resolves_to_the_start_path) {
    char out[64];
    char empty[] = "";
    char dot[] = ".";
    CHECK_EQ(wolfSSH_RealPath("/", empty, out, sizeof(out)), WS_SUCCESS);
    CHECK(!strcmp(out, "/"));
    CHECK_EQ(wolfSSH_RealPath("/", dot, out, sizeof(out)), WS_SUCCESS);
    CHECK(!strcmp(out, "/"));
}

TEST_MAIN(
    RUN(a_trusted_key_logs_in_over_the_firmwares_key_exchange);
    RUN(a_key_that_isnt_trusted_is_refused);
    RUN(the_same_seed_gives_the_same_server_bytes);
    RUN(a_failed_ecdh_key_allocation_ends_the_login_cleanly);
    RUN(an_empty_sftp_path_resolves_to_the_start_path);
)
