// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A user's own SSH key (see sshc_key.h).

#include "ssh/sshc_key.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/ed25519.h>

#include "core/config.h"
#include "core/keyprov.h"
#include "core/seal.h"
#include "ssh/sshc_known.h"

_Static_assert(SSHC_KEY_LEN == SEAL_KEY_LEN && SSHC_KEY_LEN == KEYPROV_KEY_LEN &&
               SSHC_KEY_LEN == ED25519_KEY_SIZE && SSHC_KEY_LEN == ED25519_PUB_KEY_SIZE,
               "key sizes");

#define FORMAT "SOS sealed SSH key 1"
#define TYPE   "ssh-ed25519"

#define AAD_LEN (sizeof(FORMAT) + 2 + SSHC_KEY_LEN)

static void aad(uint16_t uid, const uint8_t pub[SSHC_KEY_LEN], uint8_t out[AAD_LEN]) {
    memcpy(out, FORMAT, sizeof(FORMAT));                // with its NUL
    out[sizeof(FORMAT)] = (uint8_t)(uid >> 8);
    out[sizeof(FORMAT) + 1] = (uint8_t)uid;
    memcpy(out + sizeof(FORMAT) + 2, pub, SSHC_KEY_LEN);
}

// The public half of a seed. False on failure.
static bool public_of(const uint8_t seed[SSHC_KEY_LEN], uint8_t pub[SSHC_KEY_LEN]) {
    ed25519_key key;
    if (wc_ed25519_init(&key))
        return false;
    bool ok = !wc_ed25519_import_private_only(seed, SSHC_KEY_LEN, &key) &&
              !wc_ed25519_make_public(&key, pub, SSHC_KEY_LEN);
    wc_ed25519_free(&key);
    return ok;
}

const char *sshc_key_make(const uint8_t sealing[SSHC_KEY_LEN],
                          bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx,
                          uint16_t uid, const char *comment, sshc_key_t *k) {
    memset(k, 0, sizeof(*k));
    size_t n = strlen(comment);
    if (n > SSHC_COMMENT_MAX)
        return "comment too long";
    uint8_t seed[SSHC_KEY_LEN], a[AAD_LEN];
    const char *err = NULL;
    if (!rnd(rctx, seed, sizeof(seed)))
        err = "no random numbers";
    else if (!public_of(seed, k->pub))
        err = "making the public key failed";
    else {
        aad(uid, k->pub, a);
        seal_ctx_t s = {.have_key = true, .random = rnd, .random_ctx = rctx};
        memcpy(s.key, sealing, SSHC_KEY_LEN);
        if (!seal_seal(&s, a, sizeof(a), seed, sizeof(seed), k->sealed))
            err = "sealing failed (no random numbers?)";
        seal_wipe(&s);
    }
    keyprov_wipe(seed, sizeof(seed));
    memcpy(k->comment, comment, n + 1);
    return err;
}

const char *sshc_key_open(const uint8_t sealing[SSHC_KEY_LEN], uint16_t uid, const sshc_key_t *k,
                          uint8_t seed[SSHC_KEY_LEN]) {
    uint8_t a[AAD_LEN];
    aad(uid, k->pub, a);
    seal_ctx_t s = {.have_key = true};
    memcpy(s.key, sealing, SSHC_KEY_LEN);
    bool ok = seal_open(&s, a, sizeof(a), k->sealed, sizeof(k->sealed), seed);
    seal_wipe(&s);
    if (ok)
        return NULL;
    keyprov_wipe(seed, SSHC_KEY_LEN);
    return "it doesn't open: made before the configuration was erased, on another board or by "
           "another user, or changed since";
}

void sshc_key_blob(const uint8_t pub[SSHC_KEY_LEN], uint8_t out[SSHC_BLOB_LEN]) {
    memset(out, 0, 4);
    out[3] = sizeof(TYPE) - 1;
    memcpy(out + 4, TYPE, sizeof(TYPE) - 1);
    uint8_t *p = out + 4 + sizeof(TYPE) - 1;
    memset(p, 0, 4);
    p[3] = SSHC_KEY_LEN;
    memcpy(p + 4, pub, SSHC_KEY_LEN);
}

void sshc_key_public(const sshc_key_t *k, char out[SSHC_PUB_MAX]) {
    uint8_t blob[SSHC_BLOB_LEN];
    sshc_key_blob(k->pub, blob);
    memcpy(out, TYPE " ", sizeof(TYPE));
    size_t n = sizeof(TYPE);
    n += known_b64(blob, sizeof(blob), out + n);
    if (k->comment[0])
        snprintf(out + n, SSHC_PUB_MAX - n, " %s", k->comment);
}

size_t sshc_key_format(const sshc_key_t *k, char out[SSHC_FILE_MAX]) {
    char pub[SSHC_PUB_MAX], sealed[(SSHC_SEALED_LEN + 2) / 3 * 4 + 1];
    sshc_key_public(k, pub);
    known_b64(k->sealed, sizeof(k->sealed), sealed);
    return (size_t)snprintf(out, SSHC_FILE_MAX, FORMAT "\npublic %s\nsealed %s\n", pub, sealed);
}

// The next line of the text, which starts with `head`: what follows it, NULL if there is none.
static const char *line(const char **p, const char *end, const char *head, size_t *n) {
    size_t len = strlen(head);
    const char *nl = *p < end ? memchr(*p, '\n', (size_t)(end - *p)) : NULL;
    if (!nl || (size_t)(nl - *p) < len || memcmp(*p, head, len))
        return NULL;
    const char *s = *p + len;
    *n = (size_t)(nl - s);
    *p = nl + 1;
    return s;
}

const char *sshc_key_parse(const char *text, size_t len, sshc_key_t *k) {
    memset(k, 0, sizeof(*k));
    const char *p = text, *end = text + len;
    size_t n;
    if (!line(&p, end, FORMAT, &n) || n)
        return "not a key made by ssh-keygen on this board";
    const char *pub = line(&p, end, "public " TYPE " ", &n);
    uint8_t blob[SSHC_BLOB_LEN], again[SSHC_BLOB_LEN];
    if (!pub || n < 68 || (n > 68 && pub[68] != ' ') || n > 69 + SSHC_COMMENT_MAX ||
        config_base64_decode(pub, 68, blob, sizeof(blob)) != SSHC_BLOB_LEN)
        return "its public line isn't valid";
    memcpy(k->pub, blob + SSHC_BLOB_LEN - SSHC_KEY_LEN, SSHC_KEY_LEN);
    sshc_key_blob(k->pub, again);
    if (memcmp(blob, again, sizeof(blob)))
        return "its public line isn't valid";
    for (size_t i = 69; i < n; i++) {
        if ((unsigned char)pub[i] < 0x20 || (unsigned char)pub[i] > 0x7e)
            return "its public line isn't valid";
        k->comment[i - 69] = pub[i];
    }
    const char *sealed = line(&p, end, "sealed ", &n);
    if (!sealed || config_base64_decode(sealed, n, k->sealed, sizeof(k->sealed)) != SSHC_SEALED_LEN)
        return "its sealed line isn't valid";
    return p == end ? NULL : "there is something after its sealed line";
}
