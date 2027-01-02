// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfCrypt in the program pkg: SHA-256 and SHA-512, Ed25519, AES's counter mode and Base64, all in C. host.c has what its memory.c and
// wc_port.c would give. Random numbers are SOS's (SOS_CALL_RANDOM_KEY).

#define WOLFCRYPT_ONLY
#define NO_FILESYSTEM
#define SINGLE_THREADED
#define WOLFSSL_USE_ALIGN
#define WOLFSSL_SHA512
#define HAVE_ED25519
#define HAVE_ED25519_KEY_IMPORT
#define HAVE_ED25519_KEY_EXPORT
#define HAVE_ED25519_MAKE_KEY
#define HAVE_CURVE25519
#define NO_CURVE25519_BLINDING
#define NO_CURVED25519_128BIT
#define WOLFSSL_AES_DIRECT
#define WOLFSSL_AES_COUNTER
#define WC_NO_RNG
#define NO_RSA
#define NO_DH
#define NO_ASN
#define NO_DES3
#define NO_MD5
#define NO_MD4
#define NO_DSA
#define NO_SHA
#define NO_RC4
#define NO_PWDBASED
#define NO_HMAC
#define NO_ERROR_STRINGS
#define NO_MAIN_DRIVER
#define WOLFSSL_NO_SOCK
#define WOLFSSL_USER_IO
#define NO_WRITEV
#define SIZEOF_LONG 4
#define SIZEOF_LONG_LONG 8
#define WOLFSSL_BASE64_ENCODE
