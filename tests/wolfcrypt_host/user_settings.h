// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfCrypt built for the host tests: only what the device code under test uses (AES-XTS and
// AES-GCM for src/files/sdcrypt.c, HKDF-SHA256 for src/core/keyprov.c, SHA-1/256/384/512 and
// HMAC for src/script/script_hash.c, Ed25519 and X25519, Base64 for src/ssh/sshd.c's key
// fingerprints, ChaCha20 for src/net/netrand.c, and
// ChaCha20-Poly1305 and BLAKE2s for src/net/wg_proto.c). src/core/selftest.c's known answers built against this file until #219; with
// RSA among them they now build against wolfssl_host (tests/wolfssh_host/user_settings.h), which
// is the firmware's config/user_settings.h itself.
//
// For every primitive these tests run, the options are the firmware's (config/user_settings.h),
// so that a test passing here means the same code path passes on the board: the `crypto` health
// check's known answers close the key and encryption gates on every board if one is wrong for
// the firmware build. That happened once (#242): the firmware has an RNG, so wolfCrypt turns on
// Curve25519 blinding there, which needs an RNG on the key; this file had WC_NO_RNG, so the host
// ran the unblinded path and passed.
//
// Since #219 the board does X25519 and Ed25519 in wolfSSL's Thumb-2 assembly, which has no
// blinding, and config/user_settings.h turns blinding off for every file
// (NO_CURVE25519_BLINDING) so that all agree on curve25519_key. This file does the same, so the
// host runs the unblinded calls the board makes; if the board's setting changes, change this
// file with it.
//
// What still differs from the firmware, and why it can't matter to the tests:
// - WOLFCRYPT_ONLY, and no ASN.1 (asn.c), RSA, DH, ECC, ML-KEM, AES-SIV, CMAC, SHA-3:
//   not tested here.
// - The RNG's seed: getrandom() here (WOLFSSL_GETRANDOM, as NO_FILESYSTEM rules out
//   /dev/urandom), wc_pico_rng_gen_block (pico_rand) on the board. Only the seed source; the
//   Hash-DRBG on top is the same.
// - AES, X25519 and Ed25519: the firmware builds them with WOLFSSL_ARMASM (Thumb-2 assembly,
//   CMakeLists.txt); the host has the C code. Same results by definition; the board's own
//   `crypto` and `crypto-ssh` checks cover the assembly.
// - SHA-256's tables in RAM on the board (FLASH_QUALIFIER): placement only.
// - TARGET_EMBEDDED's platform settings (WOLFSSL_RPIPICO, WOLFSSL_USER_IO, NO_WRITEV...): not
//   crypto.
// - NO_CURVED25519_128BIT: on the host only. Without it a 64-bit host would pick the 128-bit
//   field code (fe_x25519_128.h); this keeps the 32-bit C code, the closest to the board's
//   32-bit assembly.

#define WOLFCRYPT_ONLY
#define NO_FILESYSTEM
#define SINGLE_THREADED

// --- as in config/user_settings.h --------------------------------------------------------------
#define WOLFSSL_USE_ALIGN       // also keeps GHASH's 64-bit loads aligned for UBSan
#define WOLFSSL_SMALL_STACK
#define WOLFSSL_AES_DIRECT
#define WOLFSSL_AES_COUNTER     // OpenSSH's private key files (apps/base/pkg/opensshkey.c)
#define WOLFSSL_AES_XTS
#define HAVE_AES_CBC
#define HAVE_AESGCM
#define GCM_TABLE_4BIT
#define WOLFSSL_SHA512
#define WOLFSSL_SHA384
#define HAVE_HKDF
#define HAVE_HASHDRBG           // the RNG is on, as on the board
#define HAVE_CURVE25519
#define HAVE_ED25519
#define HAVE_CHACHA             // the keystream behind lwIP's random numbers; WireGuard
#define HAVE_POLY1305           // WireGuard (src/net/wg_proto.c), with the next three
#define HAVE_XCHACHA
#define HAVE_BLAKE2
#define HAVE_BLAKE2S
#define HAVE_ED25519_KEY_IMPORT
#define HAVE_ED25519_KEY_EXPORT
#define HAVE_ED25519_MAKE_KEY
#define WOLFSSL_ED25519_STREAMING_VERIFY
#define NO_CURVE25519_BLINDING  // as on the board: the Thumb-2 assembly has none
#define NO_DES3
#define NO_MD5
#define NO_DSA
#define NO_PWDBASED
#define NO_OLD_TLS
#define WOLFSSL_BASE64_ENCODE   // and coding.c: src/ssh/sshd.c's fingerprints (tests/fuzz)

// --- host only (see above) -----------------------------------------------------------------------
#define NO_CURVED25519_128BIT
#define WOLFSSL_GETRANDOM
#define NO_RSA
#define NO_DH
#define NO_ASN
#define NO_SIG_WRAPPER
