// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keyload.h.

#include "files/keyload.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/heaptag.h"
#include "core/k1key.h"
#include "files/files.h"

void keyload_free(keyload_t *k) {
    if (k)
        wc_ForceZero(k, sizeof(*k));
    heap_release(HEAP_FILES, k);
}

static const char *load(keyload_t *k, fs_file_t *f) {
    fs_stat_t st;
    size_t len = 0, got;
    if (fs_size(f) > KEYFILE_MAX)
        return keyfile_result_text(KEYFILE_NONE);
    uint8_t *text = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, KEYFILE_MAX);
    if (!text)
        return "out of memory";
    fs_err_t err = fs_fstat(f, &st);
    do {                                // a read may give less than was asked for
        got = 0;
        if (err == FS_OK)
            err = fs_read(f, text + len, KEYFILE_MAX - len, &got);
        len += got;
    } while (err == FS_OK && got && len < KEYFILE_MAX);
    keyfile_result_t r = err == FS_OK ? keyfile_parse(text, len, &k->key) : KEYFILE_NONE;
    wc_ForceZero(text, KEYFILE_MAX);
    heap_release(HEAP_FILES, text);
    if (err != FS_OK)
        return fs_strerror(err);
    k->shared = k->key.has_private && (st.mode & 077);
    return r == KEYFILE_OK ? NULL : keyfile_result_text(r);
}

keyload_t *keyload_open(const fs_cred_t *who, const char *path, const char **why) {
    fs_file_t f;
    keyload_t *k = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*k));
    if (!k) {
        *why = "out of memory";
        return NULL;
    }
    fs_err_t err = fs_open(&f, who, path, FS_O_READ);
    *why = err == FS_OK ? load(k, &f) : fs_strerror(err);
    if (err == FS_OK)
        fs_close(&f);
    if (!*why)
        return k;
    keyload_free(k);
    return NULL;
}

const char *keyload_check(keyload_t *k) {
    uint8_t pub[K1KEY_PUBLIC];
    if (!k->key.has_private)
        return NULL;
    k1key_result_t r = k1key_public(k->key.priv, pub);
    if (r != K1KEY_OK)
        return r == K1KEY_BAD ? "a damaged key" : "out of memory";
    if (k->key.has_public && memcmp(pub, k->key.pub, sizeof(pub)))
        return "its public half is another key's";
    memcpy(k->key.pub, pub, sizeof(pub));
    k->key.has_public = true;
    return NULL;
}

void keyload_warn(shell_t *sh, const char *cmd, const char *name, const keyload_t *k, const updtrust_t *t) {
    if (k->shared)
        files_say(sh, 1, cmd, ": WARNING: others can read the private key in ", name, " ('chmod 600')", NULL);
    if (t->dev)
        shell_eprintf(sh, "%s: WARNING: a PUBLIC development key: anyone can sign with it\n", cmd);
    if (k->key.has_private && updtrust_trusted(t))
        shell_eprintf(sh, "%s: WARNING: this board trusts this key, so whoever reads the file can make firmware "
                          "for it.\nFor a board that matters, keep the key and sign on another one\n", cmd);
}
