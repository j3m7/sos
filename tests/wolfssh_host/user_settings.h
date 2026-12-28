// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSL and wolfSSH built for the host with the firmware's own settings (#296): this file
// includes config/user_settings.h, so the options that decide what wolfSSH accepts from a client
// (key exchanges, ciphers, MACs, host key and user key types, window and packet sizes, SFTP)
// are the board's, and then changes only what a host can't use. The SSH fuzz targets and
// tests/test_wolfssh_host.c build against it (wolfssl_host, wolfssh_host in tests/CMakeLists.txt).
//
// (tests/wolfcrypt_host/ is the other host wolfCrypt: a smaller WOLFCRYPT_ONLY build with only
// the primitives the other host tests use. This one is all of wolfCrypt as the firmware has it.)
//
// What differs from the firmware, and why it can't change what wolfSSH parses:
// - The RNG's seed: wolfssh_host_seed() (tests/wolfssh_host/seed.c), a fixed sequence, instead
//   of sos_rng_seed() (the master DRBG over the raw TRNG, src/core/rngmaster.h). The Hash-DRBG
//   on top is the same. Fixed so that a run can be reproduced: the server's key-exchange values
//   and nonces come out the same for the same input. Never anything but a test. Its size too:
//   ENTROPY_SCALE_FACTOR stays wolfCrypt's default (1) rather than the firmware's 4, since the
//   recorded SSH seeds (tests/fuzz) were made with it, and a longer seed gives other values. A
//   fixed seed carries no entropy at any length.
// - WOLFSSL_RPIPICO off: it only picks the Pico's RNG and clock in wolfCrypt.
// - The math: SP's C code for a 64-bit host (sp_c64.c) instead of the Cortex-M assembly
//   (sp_cortexm.c, WOLFSSL_SP_ARM_CORTEX_M_ASM, set by CMake for the firmware); AES in C
//   instead of the Thumb-2 assembly (WOLFSSL_ARMASM on aes.c only, CMakeLists.txt). Same
//   results by definition; the board's `crypto` health check covers the assembly.
// - The C types: `long` and pointers are 64-bit here, 32-bit on the board (SIZEOF_LONG_LONG 8
//   there too). wolfSSH reads the wire with word32 and word64, so what it accepts is the same.
// - ML-KEM (mlkem768x25519-sha256): config/user_settings.h turns it on for GCC 15 and later,
//   which builds the firmware. clang reports itself as GCC 4, so the same options are set here
//   for it; tests/test_wolfssh_host.c checks that the server offers that key exchange.

#ifndef SOS_WOLFSSH_HOST_USER_SETTINGS_H
#define SOS_WOLFSSH_HOST_USER_SETTINGS_H

#include "../../config/user_settings.h"

#undef WOLFSSL_RPIPICO

#undef CUSTOM_RAND_GENERATE_SEED
#include "seed.h"
#define CUSTOM_RAND_GENERATE_SEED wolfssh_host_seed
#undef ENTROPY_SCALE_FACTOR

#if !defined(WOLFSSL_HAVE_MLKEM)            // as config/user_settings.h for GCC >= 15
#define WOLFSSL_HAVE_MLKEM
#define WOLFSSL_WC_MLKEM
#define WOLFSSL_MLKEM_DYNAMIC_KEYS
#define WOLFSSL_MLKEM_ENCAPSULATE_SMALL_MEM
#define WOLFSSL_NO_MAKE_KEY
#define WOLFSSL_SHAKE128
#define WOLFSSL_SHAKE256
#define WOLFSSH_NO_NISTP384_MLKEM1024_SHA384
#define WOLFSSH_NO_NISTP256_MLKEM768_SHA256
#endif

#endif
