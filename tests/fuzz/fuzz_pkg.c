// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/base/pkg's readers: a PKG file and its signature, which come in an archive anyone can make, the keys file, the
// index a server sends, and a private key file.
// The input is each of them in turn. A PKG that is taken lists as many files as it says, each inside the
// package's places, in order.

#include <stdlib.h>
#include <string.h>

#include <stdio.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>

#include "fuzz.h"
#include "pkg/opensshkey.h"
#include "pkg/pkgfile.h"
#include "pkg/pkgrecipe.h"
#include "pkg/sshsig.h"

#define MUST(x) do { if (!(x)) abort(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *text = malloc(size ? size : 1);       // its own size: a read past the end is seen
    if (!text)
        return 0;
    if (size)
        memcpy(text, data, size);
    pkg_t p;
    unsigned line;
    if (!pkg_read(text, size, &p, &line)) {
        MUST(pkg_name_ok(p.name) && p.files && p.needs_n <= PKG_NEEDS_MAX);
        pkg_file_t f;
        char last[PKG_PATH_MAX + 1] = "";
        size_t at = 0;
        unsigned n = 0;
        for (; pkg_next_file(text, size, &at, &f); n++) {
            MUST(strcmp(last, f.path) < 0 && f.path[0] != '/' && !strstr(f.path, "/../"));
            bool library = !strncmp(f.path, "lib/", 4);
            MUST(!strncmp(f.path, "apps/", 5) || !strncmp(f.path, "bin/", 4) || !strncmp(f.path, "man/", 4) || library);
            MUST(!library || (p.library && !strchr(f.path + 4, '/') && strlen(f.path + 4) <= 31));
            strcpy(last, f.path);
        }
        MUST(n == p.files && p.library == pkg_name_library(p.name));
    }
    static pkg_offer_t o;
    const char *why = NULL;
    line = 0;
    for (size_t at = 0; pkg_next_offer(text, size, &at, &line, &o, &why);)
        MUST(!why && pkg_name_ok(o.pkg.name) && o.size && o.archive[0] != '.' && !strchr(o.archive, '/') &&
             strlen(o.archive) <= PKG_ARCHIVE_MAX && !o.pkg.files);
    static pkgrecipe_t r;
    if (!pkgrecipe_read(text, size, &r, &line)) {
        char head[PKGRECIPE_HEAD], word[PKG_PATH_MAX + 1];
        size_t n = pkgrecipe_head(&r, head);
        MUST(!pkg_read_head(head, n, &p, &line) && !strcmp(p.name, r.pkg.name));
        (void)pkgrecipe_takes(&r, "bin/a");
        (void)pkgrecipe_takes(&r, "a/b.lua");
        if (pkgrecipe_unmet(&r, word))
            MUST(word[0] && strlen(word) <= PKG_PATH_MAX);
    }
    sshsig_t s;
    if (!sshsig_read(text, size, "sos-package", &s))
        (void)sshsig_good(&s, "sos-package", text, size);
    sshsig_key_t k = {0};
    for (size_t at = 0; sshsig_next_key(text, size, &at, &k);)
        MUST(strlen(k.name) <= SSHSIG_KEY_NAME_MAX);
    // A private key file: the input as what its base64 holds, or as it is.
    char armored[OPENSSHKEY_TEXT_MAX + 64];
    int head = sprintf(armored, "-----BEGIN OPENSSH PRIVATE KEY-----\n");
    word32 b64 = OPENSSHKEY_TEXT_MAX - 80;
    bool fits = size && size < 700 && Base64_Encode_NoNl(data, (word32)size, (byte *)armored + head, &b64) == 0;
    if (fits)
        strcpy(armored + head + b64, "\n-----END OPENSSH PRIVATE KEY-----\n");
    opensshkey_t key;
    if (!opensshkey_read(text, size, &key) || (fits && !opensshkey_read(armored, strlen(armored), &key))) {
        static const uint8_t kdf[OPENSSHKEY_KDF];
        uint8_t seed[32];
        char name[OPENSSHKEY_NAME_MAX + 1];
        MUST(key.salt_len && key.salt_len <= sizeof(key.salt) && key.rounds && key.rounds <= OPENSSHKEY_ROUNDS_MAX);
        (void)opensshkey_open(&key, kdf, seed, name);
        MUST(strlen(name) <= OPENSSHKEY_NAME_MAX);
    }
    free(text);
    return 0;
}
