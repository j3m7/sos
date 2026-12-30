// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See imgread.h.

#include "files/imgread.h"

#include <string.h>

#include "core/updboard.h"
#include "files/sha256hw.h"

void imgread_start(imgread_t *r, fs_file_t *f) {
    memset(r, 0, sizeof(*r));
    r->f = f;
    updrules_find_start(&r->record, "SOS-UPDATE=");
    updrules_find_start(&r->version, "SOS-VERSION=");
}

void imgread_stop(imgread_t *r) {
    if (r->hashing && r->hw)
        sha256hw_abort();
    else if (r->hashing)
        wc_Sha256Free(&r->sha);
    r->hashing = false;
}

static imgread_result_t refused(imgread_t *r, const char *why) {
    imgread_stop(r);
    r->why = why;
    return IMGREAD_REFUSED;
}

// NULL, or why not.
static const char *get(imgread_t *r, uint32_t at, uint8_t *buf, uint32_t len) {
    size_t got = 0;
    fs_err_t err = fs_tell(r->f) == at ? FS_OK : fs_seek(r->f, at);
    if (err == FS_OK)
        err = fs_read(r->f, buf, len, &got);
    return err != FS_OK ? fs_strerror(err) : got != len ? "the file is shorter than it was" : NULL;
}

static const char *shape_text(imgread_t *r, updimg_result_t shape) {
    if (shape == UPDIMG_ON_TRIAL)
        return "a copy of a slot, not a build's sos.bin";
    if (shape == UPDIMG_SIZE)
        return "not an image: its size is wrong";
    if (shape != UPDIMG_SHAPE)
        return "not an image";
    uint32_t block = updimg_last_block(r->head, r->size + UPDIMG_TAIL);
    if (block && block < r->size) {
        uint32_t have = r->size - block < sizeof(r->buf) ? r->size - block : sizeof(r->buf);
        const char *why = get(r, block, r->buf, have);
        if (why)
            return why;
        if (updimg_sealed_again(r->buf, have))
            return "sealed again by picotool: seal the build's sos.unsealed.elf, or use 'sign' "
                   "on the sos.bin from before";
    }
    return "an image, but not one of SOS's builds";
}

static imgread_result_t start(imgread_t *r) {
    uint64_t size = fs_size(r->f);
    if (size < UPDIMG_MIN || size > UPDBOARD_MOST)
        return refused(r, shape_text(r, UPDIMG_SIZE));
    r->size = (uint32_t)size;
    const char *why = get(r, r->size - UPDIMG_TAIL, r->buf, UPDIMG_TAIL);
    if (!why)
        why = get(r, 0, r->head, UPDIMG_HEAD);
    if (why)
        return refused(r, why);
    updimg_result_t shape = updimg_parse(r->head, r->buf, r->size, UPDBOARD_MOST, &r->img);
    if (shape != UPDIMG_OK)
        return refused(r, shape_text(r, shape));
    r->hw = sha256hw_begin();
    r->hashing = r->hw || wc_InitSha256(&r->sha) == 0;
    if (!r->hashing)
        return refused(r, "the hash couldn't start");
    r->started = true;
    return IMGREAD_MORE;
}

static imgread_result_t finish(imgread_t *r) {
    uint8_t hash[32];
    bool ok = true;
    if (r->hw)
        sha256hw_finish(hash);
    else
        ok = wc_Sha256Final(&r->sha, hash) == 0;
    if (r->hw)
        r->hashing = false;
    imgread_stop(r);
    if (!ok)
        return refused(r, "the hash failed");
    uint32_t limit = updboard_limit(r->record.found ? r->record.text : NULL);
    if (!limit)
        return refused(r, "it is for a board this firmware doesn't know");
    if (r->size > limit)
        return refused(r, "it is too large for its board");
    return memcmp(hash, r->img.hash, sizeof(hash)) ? IMGREAD_DAMAGED : IMGREAD_OK;
}

imgread_result_t imgread_step(imgread_t *r) {
    if (!r->started)
        return start(r);
    uint32_t left = r->img.hashed - r->at, n = left < sizeof(r->buf) ? left : sizeof(r->buf);
    const char *why = get(r, r->at, r->buf, n);
    if (why)
        return refused(r, why);
    if (r->hw)
        sha256hw_update(r->buf, n);
    else if (wc_Sha256Update(&r->sha, r->buf, n) != 0)
        return refused(r, "the hash failed");
    updrules_find(&r->record, r->buf, n);
    updrules_find(&r->version, r->buf, n);
    r->at += n;
    return r->at == r->img.hashed ? finish(r) : IMGREAD_MORE;
}

const char *imgread_why(const imgread_t *r) {
    return r->why ? r->why : "?";
}

unsigned imgread_percent(const imgread_t *r) {
    return r->started ? (unsigned)((uint64_t)r->at * 100 / r->img.hashed) : 0;
}

const char *imgread_board(const imgread_t *r) {
    const char *name = r->record.found ? updboard_name(r->record.text) : NULL;
    return name ? name : "a board it doesn't name";
}
