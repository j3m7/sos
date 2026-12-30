// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Whether a file is an image `update install` may write to a slot (docs/design/ota.md §8): not
// "something the boot ROM would start", as bootkey.h reads a running image, but exactly the shape
// our build makes. The ROM also acts on items that no hash covers, so a file of another shape could
// carry a signed part of a real image and start other code.
//
// The shape: a loop of two blocks. The first, in the first 4 KB, is a plain image definition. The
// second ends the file, and holds, signed: IMAGE_TYPE, VECTOR_TABLE, ENTRY_POINT, LOAD_MAP,
// HASH_DEF, SIGNATURE, HASH_VALUE; unsigned: IMAGE_TYPE, LOAD_MAP, HASH_DEF, HASH_VALUE. The load
// map's entries follow each other from the file's first byte to the second block, and HASH_DEF
// counts every word before SIGNATURE (or HASH_VALUE). So the hash is the SHA-256 of the file's first
// `hashed` bytes, and what comes after them is the signature, the hash and a link checked here.
//
// Pure: it is given the file's first and last bytes, and is tested and fuzzed on the host.

#ifndef SOS_UPDIMG_H
#define SOS_UPDIMG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UPDIMG_HEAD 4096u               // the first sector
#define UPDIMG_TAIL 640u                // the last bytes: the largest block the boot ROM reads
#define UPDIMG_MIN  8192u               // smaller is no image: the head and the tail don't meet

typedef enum {
    UPDIMG_OK,
    UPDIMG_SIZE,                        // too small, not whole words, or larger than a slot
    UPDIMG_NOT_IMAGE,                   // no image definition where one must be
    UPDIMG_SHAPE,                       // an image, but not of the shape above
    UPDIMG_ON_TRIAL,                    // its trial flag is set already
} updimg_result_t;

typedef struct {
    uint32_t size;                      // the file's
    uint32_t hashed;                    // the hash is of the file's first `hashed` bytes
    uint32_t flag_at;                   // the byte with the trial flag, UPDIMG_FLAG in it: below
                                        // `hashed`, and hashed as clear
    uint8_t hash[32];                   // what the file says its hash is
    bool is_signed;
    uint8_t pubkey[64];                 // secp256k1: x, y (big-endian each)
    uint8_t sig[64];                    // r, s
} updimg_t;
#define UPDIMG_FLAG 0x80u               // PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS, in its high byte

// `head`: the file's first UPDIMG_HEAD bytes. `tail`: its last UPDIMG_TAIL. *out is filled in only
// for UPDIMG_OK. This checks no hash and no signature.
updimg_result_t updimg_parse(const uint8_t *head, const uint8_t *tail, uint32_t size,
                             uint32_t limit, updimg_t *out);

// For an image that lies in a slot, whose size isn't known. Where its last block starts, which the
// first one says; 0 if the first 4 KB hold no such image. The trial flag is in the byte at
// UPDIMG_FLAG_IN from there.
uint32_t updimg_last_block(const uint8_t *head, uint32_t limit);
#define UPDIMG_FLAG_IN 7u
// The length of the block that starts at `block`, of which `have` bytes can be read; 0 if it doesn't
// end within them. The image ends with it.
uint32_t updimg_block_len(const uint8_t *block, uint32_t have);

// Was a finished image sealed again (docs/design/signing.md §6.1)? `picotool seal` on a .bin appends a
// block, where the one there should go, and updimg_parse() says UPDIMG_SHAPE. `block`: the file from
// updimg_last_block(head, size + UPDIMG_TAIL) on, of which `have` bytes are given.
bool updimg_sealed_again(const uint8_t *block, uint32_t have);

// Signing (docs/design/signing.md §6): the last block written anew, as picotool writes it. What lies
// before it stays as it is.
#define UPDIMG_BLOCK_MAX 244u
#define UPDIMG_SIGN_ADDS 152u           // to the length of an image that isn't signed
typedef struct {
    uint32_t at;                        // where in the file it goes: the file ends with it
    uint32_t len;
    uint32_t hashed;                    // the hash is of the file up to `at`, and of so many bytes here
    uint8_t block[UPDIMG_BLOCK_MAX];
} updimg_signed_t;
// For an image that updimg_parse() took, signed already or not. `old`: its last block, which starts at
// updimg_last_block(). The signature and the hash are missing.
void updimg_sign_start(const uint8_t *head, const uint8_t *old, const updimg_t *img,
                       const uint8_t pubkey[64], updimg_signed_t *out);
void updimg_sign_finish(updimg_signed_t *out, const uint8_t hash[32], const uint8_t sig[64]);

#endif
