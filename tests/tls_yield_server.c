// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/test_tls_yield.c's and tests/test_tls_keyupdate.c's server side (tls_yield_server.h):
// OpenSSL only.

#include "msan_openssl.h"
#include "tls_yield_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

static EVP_PKEY *keys[Y_CERTS];
static X509 *certs[Y_CERTS];

static void add_ext(X509 *x, X509 *issuer, int nid, const char *value) {
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer, x, NULL, NULL, 0);
    X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, nid, value);
    if (!ext || !X509_add_ext(x, ext, -1)) {
        fprintf(stderr, "extension %d failed\n", nid);
        exit(1);
    }
    X509_EXTENSION_free(ext);
}

// Certificate `which` for keys[which], issued by `issuer` (itself: self-signed); dns: a leaf.
// The serial numbers count up from 1; the Z certificates say which of them have 0.
static void make_cert(yield_cert_t which, const char *cn, yield_cert_t issuer, const char *dns) {
    static long serial = 1;
    X509 *x = X509_new();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x),
                     which == Y_ZROOT || which == Y_ZLEAF0 ? 0 : serial++);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 86400);
    X509_set_pubkey(x, keys[which]);
    X509_NAME *name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_subject_name(x, name);         // a copy
    X509_NAME_free(name);
    X509 *by = issuer == which ? x : certs[issuer];
    X509_set_issuer_name(x, X509_get_subject_name(by));
    add_ext(x, by, NID_subject_key_identifier, "hash");
    if (issuer != which)
        add_ext(x, by, NID_authority_key_identifier, "keyid:always");
    if (dns) {
        char san[128];
        snprintf(san, sizeof(san), "DNS:%s", dns);
        add_ext(x, by, NID_basic_constraints, "critical,CA:FALSE");
        add_ext(x, by, NID_key_usage, "critical,digitalSignature");
        add_ext(x, by, NID_ext_key_usage, "serverAuth");
        add_ext(x, by, NID_subject_alt_name, san);
    } else {
        add_ext(x, by, NID_basic_constraints, "critical,CA:TRUE");
        add_ext(x, by, NID_key_usage, "critical,keyCertSign,cRLSign");
    }
    if (!X509_sign(x, keys[issuer], issuer == which ? EVP_sha256() : EVP_sha384())) {
        fprintf(stderr, "signing %s failed\n", cn);
        exit(1);
    }
    certs[which] = x;
}

void yield_chain_make(void) {
    OPENSSL_BLOCK();
    keys[Y_ROOT] = EVP_RSA_gen(2048);
    keys[Y_ROOT_OTHER] = EVP_RSA_gen(2048);
    keys[Y_INTER1] = EVP_EC_gen("P-384");
    keys[Y_INTER2] = EVP_EC_gen("P-384");
    keys[Y_LEAF] = EVP_EC_gen("P-256");
    keys[Y_OLD] = EVP_EC_gen("P-256");
    keys[Y_CROSS] = keys[Y_ROOT];               // the same key, another issuer
    EVP_PKEY_up_ref(keys[Y_ROOT]);
    keys[Y_IMP] = EVP_EC_gen("P-256");
    keys[Y_LEAF_IMP] = EVP_EC_gen("P-256");
    keys[Y_ZROOT] = EVP_EC_gen("P-256");
    keys[Y_ZLEAF] = EVP_EC_gen("P-256");
    keys[Y_ZLEAF0] = EVP_EC_gen("P-256");
    for (int i = 0; i < Y_CERTS; i++)
        if (!keys[i]) {
            fprintf(stderr, "key generation failed\n");
            exit(1);
        }
    make_cert(Y_ROOT, "SOS Yield Test Root", Y_ROOT, NULL);
    make_cert(Y_ROOT_OTHER, "SOS Yield Test Root", Y_ROOT_OTHER, NULL);
    make_cert(Y_INTER1, "SOS Yield Test Intermediate 1", Y_ROOT, NULL);
    make_cert(Y_INTER2, "SOS Yield Test Intermediate 2", Y_INTER1, NULL);
    make_cert(Y_LEAF, YIELD_HOST, Y_INTER2, YIELD_HOST);
    make_cert(Y_OLD, "SOS Yield Test Old Root", Y_OLD, NULL);
    make_cert(Y_CROSS, "SOS Yield Test Root", Y_OLD, NULL);
    make_cert(Y_IMP, "SOS Yield Test Intermediate 2", Y_ROOT_OTHER, NULL);
    make_cert(Y_LEAF_IMP, YIELD_HOST, Y_IMP, YIELD_HOST);
    make_cert(Y_ZROOT, "SOS Yield Test Root Z", Y_ZROOT, NULL);
    make_cert(Y_ZLEAF, YIELD_HOST, Y_ZROOT, YIELD_HOST);
    make_cert(Y_ZLEAF0, YIELD_HOST, Y_ZROOT, YIELD_HOST);
}

int yield_cert_der(yield_cert_t which, unsigned char *out, int cap) {
    OPENSSL_BLOCK();
    int len = i2d_X509(certs[which], NULL);
    if (len <= 0 || len > cap)
        return 0;
    unsigned char *at = out;                    // i2d_X509() moves it on
    len = i2d_X509(certs[which], &at);
    if (len > 0)
        OPENSSL_GAVE(out, (size_t)len);
    return len;
}

struct yield_server {
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *in, *out;      // memory BIOs: from the client, for the client
    unsigned char secret[32];   // yield_server_new_plain(): the server's first traffic secret
};

// A copy of x with one byte of the signature (the end of the DER) flipped.
static X509 *tampered(X509 *x) {
    unsigned char *der = NULL;
    int len = i2d_X509(x, &der);
    der[len - 3] ^= 0x55;
    const unsigned char *p = der;
    X509 *t = d2i_X509(NULL, &p, len);
    OPENSSL_free(der);
    return t;
}

static yield_versions_t versions = Y_V13;
static bool versions_no_ems;

bool yield_server_versions(yield_versions_t v, bool no_ems) {
    OPENSSL_BLOCK();
    versions = v;
    versions_no_ems = no_ems;
    if (v != Y_V11)
        return true;
    SSL_CTX *probe = SSL_CTX_new(TLS_server_method());     // built without TLS 1.1?
    bool ok = probe && SSL_CTX_set_min_proto_version(probe, TLS1_1_VERSION) == 1 &&
              SSL_CTX_set_max_proto_version(probe, TLS1_1_VERSION) == 1;
    SSL_CTX_free(probe);
    return ok;
}

yield_server_t *yield_server_new(const yield_cert_t *chain, int n, bool tamper) {
    OPENSSL_BLOCK();
    yield_server_t *s = calloc(1, sizeof(*s));
    s->ctx = SSL_CTX_new(TLS_server_method());
    static const int lowest[] = {[Y_V13] = TLS1_3_VERSION, [Y_V12] = TLS1_2_VERSION,
                                 [Y_V12_13] = TLS1_2_VERSION, [Y_V11] = TLS1_1_VERSION};
    static const int highest[] = {[Y_V13] = TLS1_3_VERSION, [Y_V12] = TLS1_2_VERSION,
                                  [Y_V12_13] = TLS1_3_VERSION, [Y_V11] = TLS1_1_VERSION};
    if (versions == Y_V11) {                    // OpenSSL's default level refuses TLS 1.1
        SSL_CTX_set_security_level(s->ctx, 0);
        SSL_CTX_set_cipher_list(s->ctx, "ALL:@SECLEVEL=0");
    }
    SSL_CTX_set_min_proto_version(s->ctx, lowest[versions]);
    SSL_CTX_set_max_proto_version(s->ctx, highest[versions]);
    if (versions_no_ems)
        SSL_CTX_set_options(s->ctx, SSL_OP_NO_EXTENDED_MASTER_SECRET);
    if (SSL_CTX_use_certificate(s->ctx, certs[chain[0]]) != 1 ||
        SSL_CTX_use_PrivateKey(s->ctx, keys[chain[0]]) != 1) {
        fprintf(stderr, "server certificate setup failed\n");
        exit(1);
    }
    for (int i = 1; i < n; i++) {
        X509 *x = certs[chain[i]];
        if (tamper && i == 1) {
            x = tampered(x);
        } else {
            X509_up_ref(x);
        }
        SSL_CTX_add_extra_chain_cert(s->ctx, x);   // takes the reference
    }
    s->ssl = SSL_new(s->ctx);
    s->in = BIO_new(BIO_s_mem());
    s->out = BIO_new(BIO_s_mem());
    BIO_set_mem_eof_return(s->in, -1);
    BIO_set_mem_eof_return(s->out, -1);
    SSL_set_bio(s->ssl, s->in, s->out);
    SSL_set_accept_state(s->ssl);
    return s;
}

void yield_server_step(yield_server_t *s) {
    OPENSSL_BLOCK();
    if (!SSL_is_init_finished(s->ssl))
        SSL_do_handshake(s->ssl);
    ERR_clear_error();
}

int yield_server_take(yield_server_t *s, char *buf, int sz) {
    OPENSSL_BLOCK();
    int n = BIO_read(s->out, buf, sz);
    if (n > 0)
        OPENSSL_GAVE(buf, (size_t)n);
    return n;
}

int yield_server_give(yield_server_t *s, const char *buf, int sz) {
    OPENSSL_BLOCK();
    return BIO_write(s->in, buf, sz);
}

int yield_server_send_n(yield_server_t *s, const void *data, int n) {
    OPENSSL_BLOCK();
    return SSL_write(s->ssl, data, n);
}

void yield_server_pad(yield_server_t *s, int to) {
    OPENSSL_BLOCK();
    SSL_set_block_padding(s->ssl, (size_t)to);
}

int yield_server_send(yield_server_t *s, const char *text) {
    OPENSSL_BLOCK();
    return SSL_write(s->ssl, text, (int)strlen(text));
}

int yield_server_recv(yield_server_t *s, char *buf, int sz) {
    OPENSSL_BLOCK();
    int n = SSL_read(s->ssl, buf, sz);
    if (n > 0)
        OPENSSL_GAVE(buf, (size_t)n);
    ERR_clear_error();
    return n;
}

static int key_update(yield_server_t *s, int kind) {
    OPENSSL_BLOCK();
    if (SSL_key_update(s->ssl, kind) != 1)
        return 0;
    int ok = SSL_do_handshake(s->ssl) == 1;      // sends it
    ERR_clear_error();
    return ok;
}

int yield_server_key_update(yield_server_t *s) { return key_update(s, SSL_KEY_UPDATE_REQUESTED); }
int yield_server_key_update_quiet(yield_server_t *s) {
    return key_update(s, SSL_KEY_UPDATE_NOT_REQUESTED);
}

// The server's traffic secret, from OpenSSL's key log ("SERVER_TRAFFIC_SECRET_0 <random> <secret>").
static void keep_secret(const SSL *ssl, const char *line) {
    yield_server_t *s = SSL_get_app_data(ssl);
    static const char name[] = "SERVER_TRAFFIC_SECRET_0 ";
    if (strncmp(line, name, sizeof(name) - 1))
        return;
    const char *hex = strrchr(line, ' ') + 1;
    for (size_t i = 0; i < sizeof(s->secret); i++) {
        unsigned v = 0;
        sscanf(hex + 2 * i, "%2x", &v);
        s->secret[i] = (unsigned char)v;
    }
}

yield_server_t *yield_server_new_plain(const yield_cert_t *chain, int n) {
    yield_server_t *s = yield_server_new(chain, n, false);
    OPENSSL_BLOCK();
    SSL_set_app_data(s->ssl, s);
    SSL_CTX_set_keylog_callback(s->ctx, keep_secret);
    SSL_set_num_tickets(s->ssl, 0);
    SSL_set_ciphersuites(s->ssl, "TLS_AES_128_GCM_SHA256");
    return s;
}

// HKDF-Expand-Label (RFC 8446, section 7.1) with no context, up to one block of SHA-256.
static void expand(const unsigned char secret[32], const char *label, unsigned char *out, int n) {
    unsigned char info[64], block[32];
    int l = snprintf((char *)info + 3, sizeof(info) - 3, "tls13 %s", label), at = 3 + l;
    info[0] = 0;
    info[1] = (unsigned char)n;
    info[2] = (unsigned char)l;
    info[at++] = 0;                 // the context's length
    info[at++] = 1;                 // the block's number
    HMAC(EVP_sha256(), secret, 32, info, (size_t)at, block, NULL);
    memcpy(out, block, (size_t)n);
}

int yield_server_packed_updates(yield_server_t *s, int n, unsigned char *out, int cap) {
    OPENSSL_BLOCK();
    unsigned char key[16], iv[12];              // the record's number is 0: iv as it is
    expand(s->secret, "key", key, sizeof(key));
    expand(s->secret, "iv", iv, sizeof(iv));
    int inner = 5 * n + 1, body = inner + 16, got = 0;
    if (5 + body > cap)
        return 0;
    const unsigned char head[5] = {23, 3, 3, (unsigned char)(body >> 8), (unsigned char)body};
    static const unsigned char update[5] = {24, 0, 0, 1, 0}, type = 22;
    memcpy(out, head, sizeof(head));
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(c, EVP_aes_128_gcm(), NULL, key, iv);
    EVP_EncryptUpdate(c, NULL, &got, head, sizeof(head));
    unsigned char *at = out + sizeof(head);
    for (int i = 0; i < n; i++, at += got)
        EVP_EncryptUpdate(c, at, &got, update, sizeof(update));
    EVP_EncryptUpdate(c, at, &got, &type, 1);
    EVP_EncryptFinal_ex(c, at + got, &got);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, out + sizeof(head) + inner);
    EVP_CIPHER_CTX_free(c);
    OPENSSL_GAVE(out, (size_t)(5 + body));
    return 5 + body;
}

int yield_server_renegotiate(yield_server_t *s) {
    OPENSSL_BLOCK();
    if (SSL_renegotiate(s->ssl) != 1)
        return 0;
    int ok = SSL_do_handshake(s->ssl) == 1;     // sends it
    ERR_clear_error();
    return ok;
}

void yield_server_free(yield_server_t *s) {
    OPENSSL_BLOCK();
    SSL_free(s->ssl);
    SSL_CTX_free(s->ctx);
    free(s);
}
