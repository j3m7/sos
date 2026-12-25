// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The key of a WPA2 network worked out on the board, so the Wi-Fi chip needn't: from a
// passphrase the chip takes 2.2 s for it at every join (net/README.md, "The stored key").
//
//   key = PBKDF2-HMAC-SHA1(passphrase, salt = the network's name, 4096 iterations, 32 bytes)
//
// (IEEE 802.11-2020, 12.7.1.3 and annex J.4). That is two blocks of 4096 HMACs each, far too
// long for one turn of the main loop, so it runs in slices (wifi_psk_step).
//
// The key is saved with the network (core/config.h) together with a check value, which says
// that it was made for this name and passphrase by this board:
//
//   check = HKDF-SHA256(key material = the owner secret,
//                       info = "SOS v1 wifi key check" || name length || name || passphrase || key),
//           8 bytes
//
// Without the owner secret the check value says nothing about the passphrase, and whoever has
// that secret opens the settings, where the passphrase is.
//
// Pure C over wolfCrypt's SHA-1 and core/keyprov.h's HKDF; unit tested on the host.

#ifndef SOS_WIFI_PSK_H
#define SOS_WIFI_PSK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha.h>

#include "core/config.h"

#define WIFI_PSK_LEN        CONFIG_WIFI_PSK_LEN
#define WIFI_PSK_CHECK_LEN  CONFIG_WIFI_PSK_CHECK_LEN
#define WIFI_PSK_HEX_LEN    (2 * WIFI_PSK_LEN)      // as the chip takes a key, without the NUL
#define WIFI_PSK_ITERATIONS 4096u
#define WIFI_PSK_SALT_MAX   36                      // RFC 6070's longest; a name has up to 32
#define WIFI_PSK_OUT_MAX    40                      // two blocks

typedef struct {
    wc_Sha inner, outer;        // HMAC-SHA1 keyed with the passphrase: after each pad
    wc_Sha work;
    uint8_t salt[WIFI_PSK_SALT_MAX];
    uint8_t d[WC_SHA_DIGEST_SIZE], u[WC_SHA_DIGEST_SIZE], t[WC_SHA_DIGEST_SIZE];
    uint8_t out[WIFI_PSK_OUT_MAX];
    uint32_t iterations, left;  // of a block; still to do in the one under way
    uint8_t salt_len, out_len, done;    // done: bytes of out that are final
    uint8_t block;              // the one under way, from 1
    bool in_block, running, failed;
} wifi_psk_job_t;

// Begin working out the key of the network `ssid` from its passphrase. False if a length is out
// of range or SHA-1 can't be set up. Neither string is kept: the caller may wipe them.
bool wifi_psk_start(wifi_psk_job_t *job, const char *passphrase, const char *ssid);

// The same derivation with everything given, for the published test vectors.
bool wifi_psk_start_raw(wifi_psk_job_t *job, const uint8_t *password, size_t password_len,
                        const uint8_t *salt, size_t salt_len, uint32_t iterations,
                        size_t out_len);

// Do up to `max_iterations` more HMACs. True when the derivation is complete (or has failed).
bool wifi_psk_step(wifi_psk_job_t *job, uint32_t max_iterations);

// Finish: the key to out (out_len bytes as started, WIFI_PSK_LEN after wifi_psk_start()), and
// the job wiped. False, with out zeroed, if the derivation didn't complete or failed.
bool wifi_psk_finish(wifi_psk_job_t *job, uint8_t *out);

// Drop a job without finishing it (wipes it).
void wifi_psk_abort(wifi_psk_job_t *job);

// The check value of a key for this name and passphrase on the board with this owner secret.
// False, with out zeroed, if it can't be made.
bool wifi_psk_check(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN], const char *ssid,
                    const char *passphrase, const uint8_t psk[WIFI_PSK_LEN],
                    uint8_t out[WIFI_PSK_CHECK_LEN]);

// Does the network hold a key that was made for its name and passphrase on this board?
// owner_secret NULL: the board has none, so no key can be checked and none is usable. A join
// hands the chip the key only when this says so, and the passphrase otherwise.
bool wifi_psk_usable(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN],
                     const config_wifi_net_t *net);

// After a connection made with the network's passphrase: is its key to be worked out now?
// Not for a key that couldn't be checked later (owner_secret NULL) or saved (can_save false),
// not for an open network, and not when the network holds a usable key already.
bool wifi_psk_wanted(const uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN], bool can_save,
                     const config_wifi_net_t *net);

// The key as the chip takes it in place of a passphrase: 64 hex digits and a NUL.
void wifi_psk_hex(const uint8_t psk[WIFI_PSK_LEN], char out[WIFI_PSK_HEX_LEN + 1]);

// Clear memory that held a key or a passphrase (not optimized away).
void wifi_psk_wipe(void *p, size_t len);

#endif
