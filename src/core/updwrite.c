// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See updwrite.h.

#include "core/updwrite.h"

#include <string.h>

enum { CHECK, ERASE, WRITE, HASH, SIGN, FIRST, OVER };

void updwrite_start(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                    uint32_t limit) {
    memset(j, 0, sizeof(*j));
    j->ops = ops;
    j->ctx = ctx;
    j->size = size;
    j->limit = limit;
    j->state = CHECK;
}

static uint32_t piece(const updwrite_t *j, uint32_t end) {
    return end - j->at < UPDWRITE_SECTOR ? end - j->at : UPDWRITE_SECTOR;
}

// Before anything is erased: is it an image, and one we may take?
static updwrite_result_t check(updwrite_t *j) {
    if (j->size < UPDIMG_MIN || j->size > j->limit) {
        j->why = UPDIMG_SIZE;
        return UPDWRITE_NOT_IMAGE;
    }
    if (!j->ops->file(j->ctx, 0, j->first, UPDIMG_HEAD) ||
        !j->ops->file(j->ctx, j->size - UPDIMG_TAIL, j->buf, UPDIMG_TAIL))
        return UPDWRITE_FILE;
    j->why = updimg_parse(j->first, j->buf, j->size, j->limit, &j->img);
    if (j->why != UPDIMG_OK)
        return UPDWRITE_NOT_IMAGE;
    if (!j->ops->key(j->ctx, &j->img))
        return UPDWRITE_KEY;
    j->state = ERASE;
    return UPDWRITE_MORE;
}

// A sector from the file to flash, the trial flag set on the way.
static updwrite_result_t write_one(updwrite_t *j) {
    uint32_t n = piece(j, j->size);
    if (!j->ops->file(j->ctx, j->at, j->buf, n))
        return UPDWRITE_FILE;
    if (j->img.flag_at - j->at < n)     // unsigned: false too when the flag comes earlier
        j->buf[j->img.flag_at - j->at] |= UPDIMG_FLAG;
    if (!j->ops->write(j->ctx, j->at, j->buf, n))
        return UPDWRITE_FLASH;
    j->at += n;
    if (j->at == j->size) {
        j->at = 0;
        j->state = HASH;
        if (!j->ops->hash_start(j->ctx))
            return UPDWRITE_HASH;
    }
    return UPDWRITE_MORE;
}

// A sector of what will run: the first from RAM, the others as flash gives them back.
static updwrite_result_t hash_one(updwrite_t *j) {
    uint32_t n = piece(j, j->img.hashed);
    const uint8_t *p = j->first;
    if (j->at) {
        j->ops->flash(j->ctx, j->at, j->buf, n);
        if (j->img.flag_at - j->at < n) {
            if (!(j->buf[j->img.flag_at - j->at] & UPDIMG_FLAG))
                return UPDWRITE_FLASH;  // the ROM would start it without a trial
            j->buf[j->img.flag_at - j->at] &= (uint8_t)~UPDIMG_FLAG;
        }
        p = j->buf;
    }
    if (!j->ops->hash_add(j->ctx, p, n))
        return UPDWRITE_HASH;
    j->at += n;
    if (j->at == j->img.hashed)
        j->state = SIGN;
    return UPDWRITE_MORE;
}

// What was written is read again as an image: the file could have changed since check().
static updwrite_result_t sign(updwrite_t *j) {
    uint8_t hash[32];
    if (!j->ops->hash_end(j->ctx, hash))
        return UPDWRITE_HASH;
    uint32_t tail = j->size - UPDIMG_TAIL;
    j->ops->flash(j->ctx, tail, j->buf, UPDIMG_TAIL);
    j->buf[j->img.flag_at - tail] &= (uint8_t)~UPDIMG_FLAG;     // in the tail: updimg.c's block is
    updimg_t now;
    if (updimg_parse(j->first, j->buf, j->size, j->limit, &now) != UPDIMG_OK ||
        now.flag_at != j->img.flag_at || now.hashed != j->img.hashed || !j->ops->key(j->ctx, &now))
        return UPDWRITE_CHANGED;
    if (memcmp(hash, now.hash, sizeof(hash)) != 0)
        return UPDWRITE_HASH;
    if (now.is_signed && !j->ops->signature(j->ctx, &now, hash))
        return UPDWRITE_SIGNATURE;
    j->state = FIRST;
    return UPDWRITE_MORE;
}

static updwrite_result_t write_first(updwrite_t *j) {
    if (j->ops->write(j->ctx, 0, j->first, UPDWRITE_SECTOR)) {
        j->ops->flash(j->ctx, 0, j->buf, UPDWRITE_SECTOR);
        if (!memcmp(j->buf, j->first, UPDWRITE_SECTOR))
            return UPDWRITE_DONE;
    }
    j->ops->write(j->ctx, 0, NULL, 0);
    return UPDWRITE_FLASH;
}

static updwrite_result_t step(updwrite_t *j) {
    switch (j->state) {
    case CHECK:
        return check(j);
    case ERASE:
        if (!j->ops->write(j->ctx, 0, NULL, 0))
            return UPDWRITE_FLASH;
        j->at = UPDWRITE_SECTOR;
        j->state = WRITE;
        return UPDWRITE_MORE;
    case WRITE:
        return write_one(j);
    case HASH:
        return hash_one(j);
    case SIGN:
        return sign(j);
    case FIRST:
        return write_first(j);
    default:
        return UPDWRITE_FLASH;          // stepped after its end
    }
}

updwrite_result_t updwrite_step(updwrite_t *j) {
    updwrite_result_t r = step(j);
    if (r != UPDWRITE_MORE)
        j->state = OVER;
    return r;
}

uint32_t updwrite_done(const updwrite_t *j) {
    switch (j->state) {
    case CHECK:
    case ERASE:
        return 0;
    case WRITE:
        return j->at;
    case HASH:
        return j->size + j->at;
    default:
        return updwrite_total(j);
    }
}

uint32_t updwrite_total(const updwrite_t *j) {
    return j->size + j->img.hashed;
}
