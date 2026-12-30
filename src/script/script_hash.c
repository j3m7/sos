// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.hash, sos.hmac and sos.hashfile on core 0: see script_hash.h.

#include "script/script_hash.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/hmac.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#if SOS_HAVE_FILES                      // sos.hashfile reads the card
#include "files/files.h"
#include "fs/fs.h"
#endif

struct script_hash_ctx {
    bool hmac;
    enum wc_HashType type;
    union {
        wc_HashAlg hash;
        Hmac hmac;
    } u;
};

static void close_file(script_hash_t *h);           // sos.hashfile's, at the end

static const enum wc_HashType types[SCRIPT_HASH_ALGS] = {
    WC_HASH_TYPE_SHA, WC_HASH_TYPE_SHA256, WC_HASH_TYPE_SHA384, WC_HASH_TYPE_SHA512,
};
static const int hmac_types[SCRIPT_HASH_ALGS] = {WC_SHA, WC_SHA256, WC_SHA384, WC_SHA512};

void script_hash_drop(script_hash_t *h) {
    close_file(h);
    if (!h->ctx)
        return;
    if (h->ctx->hmac)
        wc_HmacFree(&h->ctx->u.hmac);
    else
        wc_HashFree(&h->ctx->u.hash, h->ctx->type);
    heap_release(HEAP_LUA, h->ctx);
    h->ctx = NULL;
}

static const char *begin(script_hash_t *h, unsigned arg, const uint8_t *key, size_t len) {
    unsigned alg = arg & 0xffu;
    if (alg >= SCRIPT_HASH_ALGS)
        return "unknown hash";
    h->ctx = heap_alloc(HEAP_LUA, sizeof(*h->ctx));
    if (!h->ctx)
        return "not enough memory";
    h->ctx->hmac = (arg & SCRIPT_HASH_HMAC) != 0;
    h->ctx->type = types[alg];
    int r;
    if (h->ctx->hmac) {
        r = wc_HmacInit(&h->ctx->u.hmac, NULL, INVALID_DEVID);
        if (r == 0)
            r = wc_HmacSetKey(&h->ctx->u.hmac, hmac_types[alg], key, (word32)len);
    } else {
        r = wc_HashInit(&h->ctx->u.hash, h->ctx->type);
    }
    return r == 0 ? NULL : "the hash couldn't start";
}

const char *script_hash_step(script_hash_t *h, unsigned step, unsigned arg, const uint8_t *data,
                             size_t len, uint8_t *out, size_t *out_len) {
    const char *err = NULL;
    int r = 0;
    switch (step) {
    case SCRIPT_HASH_BEGIN:
        script_hash_drop(h);
        err = begin(h, arg, data, len);
        break;
    case SCRIPT_HASH_UPDATE:
        if (!h->ctx)
            return "no hash running";
        r = h->ctx->hmac ? wc_HmacUpdate(&h->ctx->u.hmac, data, (word32)len)
                         : wc_HashUpdate(&h->ctx->u.hash, h->ctx->type, data, (word32)len);
        break;
    case SCRIPT_HASH_FINAL:
        if (!h->ctx)
            return "no hash running";
        r = h->ctx->hmac ? wc_HmacFinal(&h->ctx->u.hmac, out)
                         : wc_HashFinal(&h->ctx->u.hash, h->ctx->type, out);
        *out_len = (size_t)wc_HashGetDigestSize(h->ctx->type);
        script_hash_drop(h);
        break;
    default:
        err = "unknown step";
        break;
    }
    if (r != 0)
        err = "the hash failed";
    if (err)
        script_hash_drop(h);
    return err;
}

#if SOS_HAVE_FILES
static void close_file(script_hash_t *h) {
    if (!h->file)
        return;
    fs_close(h->file);
    heap_release(HEAP_LUA, h->file);
    h->file = NULL;
    files_release(h->hold);
}

// Open `path` for SCRIPT_HASH_FILE. NULL, or why not.
static const char *open_file(script_hash_t *h, const fs_cred_t *who, const char *path) {
    // Small (80 B): stays in SRAM, not worth the pool (psram.md §5)
    h->file = heap_alloc_in(HEAP_LUA, HEAP_FAST, sizeof(*h->file));
    if (!h->file)
        return "not enough memory";
    fs_err_t err = fs_open(h->file, who, path, FS_O_READ);
    if (err != FS_OK) {
        heap_release(HEAP_LUA, h->file);
        h->file = NULL;
        return fs_strerror(err);                // a directory: FS_ISDIR, "is a directory"
    }
    h->hold = files_hold();
    return NULL;
}

const char *script_hash_file(script_hash_t *h, const fs_cred_t *who, const char *path, uint8_t *buf,
                             size_t cap, uint64_t budget_us, uint64_t *got) {
    *got = 0;
    if (!h->ctx || h->ctx->hmac)
        return "no hash running";
    const char *err = h->file ? NULL : open_file(h, who, path);
    uint64_t t0 = time_us_64();
    while (!err) {
        size_t n = 0;
        fs_err_t fe = fs_read(h->file, buf, cap, &n);
        if (fe != FS_OK)
            err = fs_strerror(fe);
        else if (n == 0 && *got == 0)
            close_file(h);                       // the end (said by a call that hashed nothing)
        else if (wc_HashUpdate(&h->ctx->u.hash, h->ctx->type, buf, (word32)n) != 0)
            err = "the hash failed";
        else
            *got += n;
        if (n == 0 || !loop_step_more(t0, time_us_64(), budget_us, 1))
            break;
    }
    if (err)
        script_hash_drop(h);
    return err;
}
#else
static void close_file(script_hash_t *h) { (void)h; }    // no card, no file (script_host.c answers sos.hashfile)
#endif
