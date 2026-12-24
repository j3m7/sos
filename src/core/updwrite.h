// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writing an image into the idle update slot (docs/design/ota.md §4), a sector per step. The
// slot's first sector is erased first and written last, after everything else has been read back
// from flash and checked: until then the boot ROM finds no image there, whenever the power goes.
//
// Pure: the file, the flash, the hash and the question whose signature counts are the caller's
// (update_board.c, and the host test's, which cuts the power at every point).

#ifndef SOS_UPDWRITE_H
#define SOS_UPDWRITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/updimg.h"

#define UPDWRITE_SECTOR UPDIMG_HEAD

// Offsets count from the slot's start, or the file's. Every `buf` is in the job, so in SRAM if the
// job is.
typedef struct {
    // Bytes of the file: false if they can't be read, or it is shorter.
    bool (*file)(void *ctx, uint32_t at, uint8_t *buf, uint32_t len);
    // Erase a sector and program its first len bytes (0: only erase).
    bool (*write)(void *ctx, uint32_t at, const uint8_t *buf, uint32_t len);
    void (*flash)(void *ctx, uint32_t at, uint8_t *buf, uint32_t len);
    // SHA-256: started, given the bytes in order, ended. False: it failed.
    bool (*hash_start)(void *ctx);
    bool (*hash_add)(void *ctx, const uint8_t *buf, uint32_t len);
    bool (*hash_end)(void *ctx, uint8_t hash[32]);
    // Whether this image's key, or its having none, is accepted (§8). Asked before anything is
    // erased, and again of what was written.
    bool (*key)(void *ctx, const updimg_t *img);
    // Whether img->sig is img->pubkey's signature over `hash`. Asked only for a signed image.
    bool (*signature)(void *ctx, const updimg_t *img, const uint8_t hash[32]);
} updwrite_ops_t;

typedef enum {
    UPDWRITE_MORE,                      // call again
    UPDWRITE_DONE,                      // the slot holds the image, to be started on trial
    // Nothing was erased:
    UPDWRITE_NOT_IMAGE,                 // job->why says what updimg.h found
    UPDWRITE_KEY,                       // ops->key() said no
    // The slot holds no image now (or, for UPDWRITE_FLASH, may; it can't be erased):
    UPDWRITE_FILE,                      // the file couldn't be read
    UPDWRITE_FLASH,                     // flash didn't take it
    UPDWRITE_CHANGED,                   // what was written isn't what was checked at the start: the
                                        // file changed meanwhile
    UPDWRITE_HASH,                      // the hash is wrong
    UPDWRITE_SIGNATURE,                 // the signature is
} updwrite_result_t;

typedef struct {
    const updwrite_ops_t *ops;
    void *ctx;
    uint32_t size, limit;
    updimg_t img;
    updimg_result_t why;
    int state;
    uint32_t at;                        // how far the state has come, in the file
    uint8_t first[UPDWRITE_SECTOR];     // the first sector, held back
    uint8_t buf[UPDWRITE_SECTOR];
} updwrite_t;

// A job for a file of `size` bytes and a slot of `limit`.
void updwrite_start(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                    uint32_t limit);

// The next step: at most one sector erased and programmed, or one hashed, or one signature checked.
// After anything but UPDWRITE_MORE the job is over. A job can be dropped at any step: the slot then
// holds no image, or before the first erase what it held.
updwrite_result_t updwrite_step(updwrite_t *j);

// Bytes written or hashed so far, of updwrite_total().
uint32_t updwrite_done(const updwrite_t *j);
uint32_t updwrite_total(const updwrite_t *j);

#endif
