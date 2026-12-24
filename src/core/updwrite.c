// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See updwrite.h.

#include "core/updwrite.h"

#include <string.h>

enum { CHECK, READ, VOUCH, ERASE, WRITE, BACK, COMPARE, FIRST, OVER };

void updwrite_start(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                    uint32_t limit) {
    memset(j, 0, sizeof(*j));
    j->ops = ops;
    j->ctx = ctx;
    j->size = size;
    j->limit = limit;
    j->state = CHECK;
}

void updwrite_start_back(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                         uint32_t limit) {
    updwrite_start(j, ops, ctx, size, limit);
    j->in_place = true;
}

static uint32_t piece(const updwrite_t *j, uint32_t end) {
    return end - j->at < UPDWRITE_SECTOR ? end - j->at : UPDWRITE_SECTOR;
}

static updwrite_result_t go(updwrite_t *j, int state, uint32_t at) {
    j->state = state;
    j->at = at;
    return UPDWRITE_MORE;
}

// Is it an image, by its two ends, and one whose key we take?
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
    return j->ops->hash_start(j->ctx) ? go(j, READ, 0) : UPDWRITE_HASH;
}

// The part of a piece of n bytes at j->at that is hashed.
static uint32_t to_hash(const updwrite_t *j, uint32_t n) {
    if (j->at >= j->img.hashed)
        return 0;
    return j->img.hashed - j->at < n ? j->img.hashed - j->at : n;
}

static updwrite_result_t read_one(updwrite_t *j) {
    uint32_t n = piece(j, j->size), h = to_hash(j, n);
    if (!j->ops->file(j->ctx, j->at, j->buf, n))
        return UPDWRITE_FILE;
    if (h && !j->ops->hash_add(j->ctx, j->buf, h))
        return UPDWRITE_HASH;
    if (h)
        j->ops->scan(j->ctx, j->buf, h);
    j->at += n;
    return j->at == j->size ? go(j, VOUCH, 0) : UPDWRITE_MORE;
}

static updwrite_result_t vouch(updwrite_t *j) {
    uint8_t hash[32];
    if (!j->ops->hash_end(j->ctx, hash) || memcmp(hash, j->img.hash, sizeof(hash)) != 0)
        return UPDWRITE_HASH;
    if (!j->ops->kind(j->ctx))
        return UPDWRITE_KIND;
    if (j->img.is_signed && !j->ops->signature(j->ctx, &j->img))
        return UPDWRITE_SIGNATURE;
    return go(j, ERASE, 0);
}

// A sector of the file in j->buf, the trial flag set in it if it is there.
static bool with_flag(updwrite_t *j, uint32_t n) {
    if (!j->ops->file(j->ctx, j->at, j->buf, n))
        return false;
    if (j->img.flag_at - j->at < n)     // unsigned: false too when the flag comes earlier
        j->buf[j->img.flag_at - j->at] |= UPDIMG_FLAG;
    return true;
}

static updwrite_result_t erase(updwrite_t *j) {
    uint32_t next = UPDWRITE_SECTOR;
    if (j->in_place) {                  // before anything is erased: this one can't be read again
        j->at = next = j->img.flag_at / UPDWRITE_SECTOR * UPDWRITE_SECTOR;
        uint32_t n = piece(j, j->size);
        if (!with_flag(j, n))
            return UPDWRITE_FILE;
        if (!j->ops->keep(j->ctx, j->at, j->buf, n))
            return UPDWRITE_FLASH;
    }
    j->erased = j->ops->write(j->ctx, 0, NULL, 0);
    return j->erased ? go(j, WRITE, next) : UPDWRITE_FLASH;
}

// A sector from the file to flash, the trial flag set on the way.
static updwrite_result_t write_one(updwrite_t *j) {
    uint32_t n = piece(j, j->size);
    if (!with_flag(j, n))
        return UPDWRITE_FILE;
    if (!j->ops->write(j->ctx, j->at, j->buf, n))
        return UPDWRITE_FLASH;
    j->at += n;
    if (j->at < j->size && !j->in_place)
        return UPDWRITE_MORE;
    return j->ops->hash_start(j->ctx) ? go(j, BACK, 0) : UPDWRITE_CHANGED;
}

// A sector of what will run: the first from RAM, the others as flash gives them back.
static updwrite_result_t back_one(updwrite_t *j) {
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
        return UPDWRITE_CHANGED;
    j->at += n;
    return j->at == j->img.hashed ? go(j, COMPARE, 0) : UPDWRITE_MORE;
}

// The hash that was vouched for, and after the hashed bytes the same signature, hash and link.
static updwrite_result_t compare(updwrite_t *j) {
    uint8_t hash[32];
    uint32_t tail = j->size - UPDIMG_TAIL;
    updimg_t now;
    if (!j->ops->hash_end(j->ctx, hash) || memcmp(hash, j->img.hash, sizeof(hash)) != 0)
        return UPDWRITE_CHANGED;
    j->ops->flash(j->ctx, tail, j->buf, UPDIMG_TAIL);
    j->buf[j->img.flag_at - tail] &= (uint8_t)~UPDIMG_FLAG;     // in the tail: updimg.c's block is
    if (updimg_parse(j->first, j->buf, j->size, j->limit, &now) != UPDIMG_OK ||
        now.hashed != j->img.hashed || memcmp(now.hash, j->img.hash, sizeof(now.hash)) != 0 ||
        memcmp(now.pubkey, j->img.pubkey, sizeof(now.pubkey)) != 0 ||
        memcmp(now.sig, j->img.sig, sizeof(now.sig)) != 0)
        return UPDWRITE_CHANGED;
    return go(j, FIRST, 0);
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
    case READ:
        return read_one(j);
    case VOUCH:
        return vouch(j);
    case ERASE:
        return erase(j);
    case WRITE:
        return write_one(j);
    case BACK:
        return back_one(j);
    case COMPARE:
        return compare(j);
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
        return 0;
    case READ:
        return j->at;
    case VOUCH:
    case ERASE:
        return j->size;
    case WRITE:
        return j->size + j->at;
    case BACK:
        return 2 * j->size + j->at;
    default:
        return updwrite_total(j);
    }
}

uint32_t updwrite_total(const updwrite_t *j) {
    return 2 * j->size + j->img.hashed;
}
