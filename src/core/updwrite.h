// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writing an image into the idle update slot (docs/design/ota.md §4), a sector per step. The file
// is read through and checked before anything is erased. The slot's first sector is then erased
// first and written last, after everything else has been read back from flash and found to be what
// was checked: until then the boot ROM starts nothing from there, whenever the power goes. (In the
// middle of that last write the blocks can already be found, but not the hash they give.)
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
    // Whether this image's key, or its having none, is accepted (§8). Asked first.
    bool (*key)(void *ctx, const updimg_t *img);
    // The hashed bytes, in order, and then whether what they say the image is (its SOS-UPDATE
    // record) is for this board. Never the bytes after them, which no signature covers.
    void (*scan)(void *ctx, const uint8_t *buf, uint32_t len);
    bool (*kind)(void *ctx);
    // Whether img->sig is img->pubkey's signature over img->hash, which is the file's hash. Asked
    // only for a signed image.
    bool (*signature)(void *ctx, const updimg_t *img);
    // Only for updwrite_start_back(): keep a copy of the whole sector at `at`, which is about to be
    // erased and written again with this in it.
    bool (*keep)(void *ctx, uint32_t at, const uint8_t *buf, uint32_t len);
} updwrite_ops_t;

typedef enum {
    UPDWRITE_MORE,                      // call again
    UPDWRITE_DONE,                      // the slot holds the image, to be started on trial
    // Nothing was erased:
    UPDWRITE_NOT_IMAGE,                 // job->why says what updimg.h found
    UPDWRITE_KEY,                       // ops->key() said no
    UPDWRITE_KIND,                      // ops->kind() did
    UPDWRITE_HASH,                      // the file's hash isn't what it says, or couldn't be taken
    UPDWRITE_SIGNATURE,                 // its signature is wrong
    // Nothing, or job->erased: then the slot holds no image now.
    UPDWRITE_FILE,                      // the file couldn't be read
    UPDWRITE_FLASH,                     // flash didn't take it
    UPDWRITE_CHANGED,                   // what is in flash isn't what was checked: the file changed
                                        // meanwhile, or flash didn't take a byte
} updwrite_result_t;

typedef struct {
    const updwrite_ops_t *ops;
    void *ctx;
    uint32_t size, limit;
    updimg_t img;
    updimg_result_t why;
    bool in_place;                      // updwrite_start_back()
    bool erased;                        // the slot's first sector was
    int state;
    uint32_t at;                        // how far the state has come, in the file
    uint8_t first[UPDWRITE_SECTOR];     // the first sector, held back
    uint8_t buf[UPDWRITE_SECTOR];
} updwrite_t;

// A job for a file of `size` bytes and a slot of `limit`.
void updwrite_start(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                    uint32_t limit);

// `update back` (§6): the "file" is the slot itself, but for its first sector, whose copy was kept
// elsewhere, and for the trial flag, which ops->file() gives as clear. Checked in the same way;
// then only the sector with the flag is written again, and the first one.
void updwrite_start_back(updwrite_t *j, const updwrite_ops_t *ops, void *ctx, uint32_t size,
                         uint32_t limit);

// The next step: at most a sector read, or erased and programmed, or one signature checked.
// After anything but UPDWRITE_MORE the job is over. A job can be dropped at any step: the slot then
// holds no image, or before the first erase what it held.
updwrite_result_t updwrite_step(updwrite_t *j);

// Bytes read, written and read back so far, of updwrite_total().
uint32_t updwrite_done(const updwrite_t *j);
uint32_t updwrite_total(const updwrite_t *j);

#endif
