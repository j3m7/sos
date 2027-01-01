/* user_settings.h
 *
 * Copyright (C) 2006-2023 wolfSSL Inc.
 *
 * This file is part of wolfSSL.
 *
 * wolfSSL is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * wolfSSL is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1335, USA
 */

/* SOS: wolfSSL/wolfSSH settings, derived from pico-sshd's wolfssl/user_settings.h.
 * Changes: no WOLFSSH_ALLOW_USERAUTH_NONE (never accept unauthenticated logins),
 * HAVE_ED25519_MAKE_KEY (on-device host key generation), debug logging only with
 * SOS_WOLF_DEBUG rather than in every non-NDEBUG build, WOLFSSH_TERM + NO_TERMIOS so
 * interactive sessions with a pty request are accepted, WOLFSSL_MLKEM_DYNAMIC_KEYS to keep
 * ML-KEM key buffers on the heap rather than the stack. TLS: a TLS 1.3 and 1.2 client (no
 * WOLFCRYPT_ONLY, NO_WOLFSSL_SERVER) with SNI, ALPN and the keying-material
 * exporter, P-384 for certificate chains, and AES-SIV (with CMAC/CTR/direct AES) for NTS.
 *
 * Example wolfSSL user settings with #if 0/1 gates to enable/disable algorithms and features.
 * This file is included with wolfssl/wolfcrypt/settings.h when WOLFSSL_USER_SETTINGS is defined.
 * Based on IDE/GCC-ARM/Headers/user_settings.h
 */

#ifndef WOLFSSL_USER_SETTINGS_H
#define WOLFSSL_USER_SETTINGS_H

#ifdef __cplusplus
extern "C"
{
#endif

#include <stdio.h>
#include <time.h>
#define TARGET_EMBEDDED

/* TLS client (src/tls/tls.c) over lwIP through custom I/O callbacks, no server: TLS 1.3, and
   TLS 1.2 for the servers that have no 1.3 (#1326, decided 2026-12-16; cdn.kernel.org is one).
   Which connection may go down to 1.2 is src/tls/tls_versions.c's (never NTS-KE: RFC 8915,
   section 3). TLS 1.2 is built to RFC 9325:
   - WOLFSSL_AEAD_ONLY: ECDHE with AES-GCM or ChaCha20-Poly1305 and nothing else (sections 4.1,
     4.2). No CBC suite, so no SHA-1 MAC; no static RSA or DHE either (WOLFSSL_STATIC_RSA
     unset, NO_DH).
   - NO_OLD_POLY1305: not the ChaCha20 suite numbers of before RFC 7905 (0xcc13, 0xcc14).
   - HAVE_EXTENDED_MASTER: the extended master secret (RFC 7627; section 3.5 has "MUST
     support"). tls_versions.c goes further and refuses a server without it, which RFC 7627
     (section 5.2) says a client should do unless it means to work with legacy servers.
   - HAVE_SERVER_RENEGOTIATION_INFO: the hello carries renegotiation_info (RFC 5746), and
     wolfSSL refuses a TLS 1.2 server that doesn't acknowledge it, its default with this
     option (section 3.5: "It is not safe for a client to connect to a TLS 1.2 server that
     does not support renegotiation_info"). SOS never renegotiates (no
     HAVE_SECURE_RENEGOTIATION).
   - NO_OLD_TLS, below: nothing before 1.2 (section 3.1.1), and with it no SHA-1 signature
     offered or taken (section 4.5; no WOLFSSL_ALLOW_TLS_SHA1).
   - Not built at all: TLS compression (section 3.3; no HAVE_LIBZ), session tickets and
     resumption (HAVE_SESSION_TICKET unset, NO_SESSION_CACHE), truncated HMAC (section 4.6).
   tests/test_tls_yield.c reads the hello this build sends and holds it to these, list by
   list. The order of the TLS 1.2 suites is wolfSSL's (ECDSA and AES-256 first), not section
   4.2.1's "ECDHE-RSA with AES-128-GCM first"; the server picks among suites of one kind. */
#define NO_WOLFSSL_SERVER
#define WOLFSSL_AEAD_ONLY
#define NO_OLD_POLY1305
#define HAVE_EXTENDED_MASTER
#define HAVE_SERVER_RENEGOTIATION_INFO
#define HAVE_SNI
#define HAVE_ALPN
#define HAVE_KEYING_MATERIAL    /* TLS exporter: NTS-KE derives its keys with it */
#define WOLFSSL_AES_SIV         /* NTS AEAD (AEAD_AES_SIV_CMAC_256); needs CMAC, CTR, direct */
#define WOLFSSL_AES_COUNTER
#define WOLFSSL_AES_DIRECT
#define WOLFSSL_AES_XTS         /* SD card encryption (src/files/sdcrypt.c) */
/* One wolfSSL_connect() call per certificate of the server's chain (#219): verifying a chain
   (3x P-384 and an RSA-4096 for letsencrypt.org) took ~350 ms in one call, holding the main loop.
   WOLFSSL_ASYNC_CERT_YIELD makes ProcessPeerCerts() return WC_PENDING_E after each chain
   certificate and after the leaf, with no event queued: tls.c just calls wolfSSL_connect()
   again on the next pass. What is verified, and the verdict, are unchanged.
   It exists only under WOLFSSL_ASYNC_CRYPT, which is here for it alone: WC_ASYNC_NO_CRYPT,
   _PKI and _HASH turn off every asynchronous wolfCrypt operation (none sets
   WC_ASYNC_ENABLE_*), so all crypto still runs to the end in the call that starts it, for TLS,
   wolfSSH and SOS alike. WOLFSSL_ASYNC_CRYPT needs a "backend": HAVE_PK_CALLBACKS is the
   smallest (no callback is ever set, so nothing goes through it); the software backend
   (WOLFSSL_ASYNC_CRYPT_SW) doesn't link under WOLFSSL_RSA_PUBLIC_ONLY. async.c's thread and
   sleep helpers are POSIX-only and unused. Cost (debug build): ~7 KB of code, and a 36-152 B
   async context in each wolfCrypt object (WOLFSSL +160 B, Aes +112, Hmac +152, SHA-256 +36). */
#define WOLFSSL_ASYNC_CRYPT
#define WOLFSSL_ASYNC_CERT_YIELD
#define WC_ASYNC_NO_CRYPT
#define WC_ASYNC_NO_PKI
#define WC_ASYNC_NO_HASH
#define HAVE_PK_CALLBACKS
#define WC_NO_ASYNC_THREADING
#define WC_NO_ASYNC_SLEEP
#define NO_ECC_CACHE_CURVE      /* WOLFSSL_ASYNC_CRYPT would turn it on: keep the curves as before */
/* Lookup tables in SRAM for the files CMakeLists.txt marks (sha256.c). AES uses wolfSSL's Thumb-2
   assembly (CMakeLists.txt), whose tables are fine in flash; the C AES's were not. */
#ifdef SOS_WOLFCRYPT_TABLES_IN_RAM
#define FLASH_QUALIFIER __attribute__((section(".time_critical.wolfcrypt_tables")))
#endif
#define WOLFSSL_NO_SOCK
/* Aligned members in wolfCrypt's structs. aes.c and the Thumb-2 AES assembly are built with
   WOLFSSL_ARMASM (CMakeLists.txt), which turns this on and changes struct Aes: every file must
   agree on the layout. It also aligns GHASH's local buffer. */
#define WOLFSSL_USE_ALIGN
//#define WOLFSSL_SP_NO_DYNSTACK

#define WOLFSSL_WOLFSSH
#define WOLFSSL_RPIPICO
#define WOLFSSH_SMALL_STACK
#define WOLFSSH_KEYGEN
/* Accept pty-req so interactive `ssh host` works; there is no POSIX tty to apply modes to. */
#define WOLFSSH_TERM
/* window-change is handled only with WOLFSSH_SHELL as well (internal.c): the shell's line editing
   redraws a wrapped line at the new width (src/ssh/pico-sshd term_resize_cb, #355). In the library
   it adds nothing else: every other use is "WOLFSSH_TERM || WOLFSSH_SHELL". A window-change on a
   channel without a pty is refused. */
#define WOLFSSH_SHELL
#define NO_TERMIOS
/* No chacha20-poly1305@openssh.com (new in wolfSSH 1.7.0, and first in its list): OpenSSH's clients
   ask for it first, so every session would change from AES to it. Not measured on a board. */
#define WOLFSSH_NO_CHACHA20_POLY1305
/* SFTP on the SD card, with wolfSSH's user file system: wolfsftp.c is compiled through
 * src/ssh/sftp_wolf.c, which defines every file macro it uses, onto SOS's file layer (src/fs) and
 * src/ssh/sftp_fs.c (wolfSSH's FatFs port, WOLFSSH_FATFS, until #1196: its file functions dropped
 * the file offset). With NO_FILESYSTEM (below), wolfssh/port.h defines none of them itself. A
 * target with no card (SOS_HAVE_FILES 0) has no SFTP: src/ssh/sftp_none.c ends such a session. */
#if SOS_HAVE_FILES
#define WOLFSSH_SFTP
#define WOLFSSH_USER_FILESYSTEM
/* A path in SFTP is Linux's, as on the card (#1426): '/' alone separates and no name is a drive.
 * wolfSSH's defaults also split at '\\' and take "a:x" for an absolute Windows path, which would
 * put it in "/" and not in the user's home. */
#define WOLFSSH_SFTP_DELIM "/"
#define WOLFSSH_SFTP_IS_DELIM(x) ((x) == '/')
#define WOLFSSH_SFTP_IS_WINPATH(x, y) 0
#endif
/* The largest file offset wolfSSH accepts. Its default is 2 GiB - 1 without SIZEOF_OFF_T 8, which
 * would refuse a SETSTAT size of 2 GiB or more (#676). SOS's file functions take the full 64-bit
 * offset and refuse what the card can't hold themselves (src/ssh/sftp_fs.c).
 * In wolfsftp.c only SETSTAT/FSETSTAT's sizes use it; reads and writes go to sftp_fs.c with the
 * request's two offset words, never through wResolveOffset(). */
#define WOLFSSH_MAX_FILE_OFFSET 0x7FFFFFFFFFFFFFFFULL
/* WOLFSSH_MAX_SFTP_RW stays at wolfSSH's default, 32 KB: wolfSSH refuses (fatally) a READ for
 * more than it, and OpenSSH's sftp asks for 32 KB. Each request is handled in one main-loop pass,
 * so a 32 KB reply holds the loop while it's encrypted (see docs/files.md,
 * "File transfer (SFTP)"). */
/* At most 32 entries in one READDIR reply (upstream's default is
 * 100): a reply is built whole in the heap before it's sent. On dev-1 (Release), listing a
 * directory of 250 files with ~31-character names over sftp raised the ssh/tls heap peak from
 * 51,732 to 70,572 bytes (+18.8 KB for a 100-entry reply) and the heap top by 8.2 KB; 32 entries
 * take about a third of that. A large directory just takes more requests. */
#ifndef WOLFSSH_MAX_SFTP_READDIR
#define WOLFSSH_MAX_SFTP_READDIR 32
#endif

/* The hybrid post-quantum SSH key exchange (mlkem768x25519-sha256). About 30 KB of flash with
 * SHA-3; why it is on anyway: "Key exchange" in src/ssh/README.md (issue #120). */
#if __GNUC__ >= 15
#define WOLFSSL_HAVE_MLKEM
#define WOLFSSL_WC_MLKEM
/* Keep ML-KEM key vectors (4 KB inline) off the stack: wolfSSH puts an MlKemKey on the
 * stack during key exchange, which otherwise pushes peak stack use past 7 KB. */
#define WOLFSSL_MLKEM_DYNAMIC_KEYS
/* The exchange's working memory one polynomial at a time: a login's heap peak is 8 KB lower (40.9 to
 * 32.7 KB on a Pico Plus 2 W), and the exchange takes as long (#1459). */
#define WOLFSSL_MLKEM_ENCAPSULATE_SMALL_MEM
#define WOLFSSL_NO_MAKE_KEY
#define WOLFSSL_SHAKE128
#define WOLFSSL_SHAKE256
#define WOLFSSH_NO_NISTP384_MLKEM1024_SHA384
#define WOLFSSH_NO_NISTP256_MLKEM768_SHA256
#endif

#define NO_FAILURE_ON_REJECTED
/* SSH channel window and largest packet. With a 4 KB window the sender stopped every 4 KB and
   waited a round trip for the window to reopen; 16 KB / 4 KB about tripled SFTP throughput on
   Wi-Fi with lost packets, for about 12 KB more heap per active session. 32 KB / 8 KB measured
   no better. */
#define DEFAULT_WINDOW_SZ 16384
#define DEFAULT_MAX_PACKET_SZ 4096
/* That window is an SFTP session's. Every channel opens with this one, which a shell keeps (what
   it is sent, typing and pastes, needs no more), and an SFTP channel grows to DEFAULT_WINDOW_SZ
   once its subsystem request is seen (src/ssh/pico-sshd/server.c): wolfSSH's channel buffer is
   the window's size, so a shell session holds 12 KB less. CMakeLists.txt sets it. */
#ifndef SOS_SSH_WND_INITIAL
#define SOS_SSH_WND_INITIAL 4096
#endif
#define PICO_SSHD_SSH_WND_INITIAL SOS_SSH_WND_INITIAL
/* An SFTP session's large buffers, its requests and replies with their file data (src/ssh/sftp_wolf.c)
   and its grown channel window (src/ssh/patches/wolfssh-channel-grow.patch), go to PSRAM on a board
   that has it (core/cryptoheap.h; docs/design/psram.md §3.3). Elsewhere they are WMALLOC()'s. */
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2 && !defined(__ASSEMBLER__)
#include "../src/core/cryptoheap.h"
#define WOLFSSH_SFTP_BUFFER_MALLOC(n, h) cryptoheap_alloc_bulk(n)
#endif
/* Until a user is authenticated, packets are held to 8 KB instead of MAX_PACKET_SZ's 35,000
   bytes (src/ssh/patches/wolfssh-preauth-packet.patch). The largest then, a client's KEXINIT,
   is about 2 KB: logins are by Ed25519 or ECDSA key only. */
#define WOLFSSH_PREAUTH_MAX_PACKET_SZ 8192
/* The SSH client's limit, for its whole session (src/ssh/patches/wolfssh-client.patch): a server's
   data packets keep to the DEFAULT_MAX_PACKET_SZ it is told. */
#define WOLFSSH_CLIENT_MAX_PACKET_SZ 8192
/* What the SSH client tells a server about its terminal (the same patch): a client's terminal
   resize context, if set, points to one of these. */
#define WOLFSSH_CLIENT_TERMINAL
#ifndef __ASSEMBLER__
struct wolfssh_client_terminal {
    const char *name;
    unsigned columns, rows;
};
#endif

#if 0
extern time_t ssh_server_my_time(time_t *);
#define XTIME(t) ssh_server_my_time(t)
#endif

/* ------------------------------------------------------------------------- */
/* Platform */
/* ------------------------------------------------------------------------- */
#define WOLFSSL_GENERAL_ALIGNMENT 4
#define SIZEOF_LONG_LONG 8
#if 0
#define NO_64BIT /* disable use of 64-bit variables */
#endif

#ifdef TARGET_EMBEDDED
/* disable mutex locking */
#define SINGLE_THREADED

/* reduce stack use. For variables over 100 bytes allocate from heap */
#define WOLFSSL_SMALL_STACK

/* Disable the built-in socket support and use the IO callbacks.
 * Set IO callbacks with wolfSSL_CTX_SetIORecv/wolfSSL_CTX_SetIOSend
 */
#define WOLFSSL_USER_IO
#endif

/* ------------------------------------------------------------------------- */
/* Math Configuration */
/* ------------------------------------------------------------------------- */
/* Wolf Single Precision Math */
#if 1
#define SP_INT_BITS 4096 /* generic math up to RSA-4096: key sizes SP has no code for */
/* RSA verify (TLS certificate chains, CertificateVerify) for 2048-, 3072- and 4096-bit keys in
   SP's Cortex-M assembly (sp_cortexm.c), not the generic sp_int.c code: RSA-4096 took 82 ms and
   RSA-2048 22 ms on the generic code (#219). Other key sizes still take the generic code.
   WOLFSSL_HAVE_SP_DH is here only because sp_cortexm.c doesn't build without it under
   WOLFSSL_RSA_PUBLIC_ONLY with WOLFSSL_SP_4096: the 4096-bit multiply uses sp_2048_mask_64,
   which is built only for DH or RSA private keys. NO_DH stays: nothing calls the DH code, and
   the linker drops it (no byte of it is in the image). */
#define WOLFSSL_HAVE_SP_RSA
#define WOLFSSL_HAVE_SP_DH
#define WOLFSSL_SP_4096 /* RSA-4096 (RSA-2048 and -3072 come with WOLFSSL_HAVE_SP_RSA) */
#define WOLFSSL_HAVE_SP_ECC
#define WOLFSSL_SP_384 /* ECC 384-bit SECP384R1 support (TLS certificate chains) */

// #define WOLFSSL_SP_CACHE_RESISTANT
//#define WOLFSSL_SP_MATH     /* only SP math - disables integer.c/tfm.c */
#define WOLFSSL_SP_MATH_ALL /* use SP math for all key sizes and curves */

    // #define WOLFSSL_SP_NO_MALLOC
    // #define WOLFSSL_SP_DIV_32 /* do not use 64-bit divides */

#ifdef TARGET_EMBEDDED
/* use smaller version of code */
//#define WOLFSSL_SP_SMALL
#else
/* SP Assembly Speedups - specific to chip type */
#define WOLFSSL_SP_ASM
#endif
/* Handled in CMake */
    // #define WOLFSSL_SP_X86_64
    // #define WOLFSSL_SP_X86
    // #define WOLFSSL_SP_ARM32_ASM
    // #define WOLFSSL_SP_ARM64_ASM
    // #define WOLFSSL_SP_ARM_THUMB_ASM
    // #define WOLFSSL_SP_ARM_CORTEX_M_ASM
#elif 1
/* Fast Math (tfm.c) (stack based and timing resistant) */
#define USE_FAST_MATH
#define TFM_TIMING_RESISTANT
#else
/* Normal (integer.c) (heap based, not timing resistant) - not recommended*/
#define USE_INTEGER_HEAP_MATH
#endif

/* ------------------------------------------------------------------------- */
/* Crypto */
/* ------------------------------------------------------------------------- */
/* RSA */
#undef NO_RSA
#if 0
#ifdef USE_FAST_MATH
/* Maximum math bits (Max RSA key bits * 2) */
#define FP_MAX_BITS 4096
#endif
#endif

#if 1 /* RSA: certificate chains */
#define WOLFSSL_RSA_PUBLIC_ONLY /* verify only: a TLS client without its own certificate */
#define WOLFSSH_NO_RSA          /* SSH stays as before: no RSA host keys or RSA logins */
/* half as much memory but twice as slow */
// #define RSA_LOW_MEM

/* Enables blinding mode, to prevent timing attacks */
#define WC_RSA_BLINDING

/* RSA PSS Support */
#define WC_RSA_PSS
#else
#define NO_RSA
#endif

/* DH */
#undef NO_DH
#if 0
/* Use table for DH instead of -lm (math) lib dependency */
#if 1
#define WOLFSSL_DH_CONST
#define HAVE_FFDHE_2048
    // #define HAVE_FFDHE_4096
    // #define HAVE_FFDHE_6144
    // #define HAVE_FFDHE_8192
#endif
#else
#define NO_DH
#endif

/* The smallest keys a certificate may have, root or chain (#499, audit F132): RSA 2048 and ECC
   256 bits, up from wolfSSL's defaults of 1024 and 224. They matter most for roots a person
   approves (`tls roots approve`/`add`), where a weak key would otherwise pass unnoticed. The
   SSH side uses Ed25519, P-256 and X25519 only. A smaller key fails with RSA_KEY_SIZE_E or
   ECC_KEY_SIZE_E (tls.c and trust.c name them). */
#define WOLFSSL_MIN_RSA_BITS 2048
#define WOLFSSL_MIN_ECC_BITS 256

/* A certificate with serial number 0 is taken (#1145). RFC 5280 4.1.2.2 has CAs issue positive
   serials and has those who verify cope with the ones that aren't; wolfSSL refuses 0 unless
   this is set. Roots in use have it (in Mozilla's list: Go Daddy Root Certificate Authority -
   G2, Starfield's two G2 roots, and others). wolfSSL's own exemption is for a self-signed CA
   parsed as a trust anchor (CA_TYPE) only, which leaves three things broken that this fixes:
   - a server that sends such a root with its chain: every certificate sent is parsed as a
     chain certificate before a trusted one is looked for, and the handshake ends there
     (tests/test_tls_yield.c);
   - `tls roots add`: whether a downloaded root is self-signed is found by verifying it with
     itself (certcheck.c), and wolfSSL verifies no signature for a certificate parsed as
     CA_TYPE, so that check can't use the exemption;
   - the checks before a root is loaded or listed (trust.c, certstore.c), which parse it as an
     ordinary certificate.
   The cost: a serial of 0 below a root passes too, as it does in OpenSSL. SOS checks no
   revocation (docs/tls.md), the one place a serial number is used, so nothing rests on it;
   the signature chain, names, dates, key sizes and CA checks are as before. The option
   changes nothing else in what SOS builds (no certificate generation). */
#define WOLFSSL_ASN_ALLOW_0_SERIAL

/* ECC */
#undef HAVE_ECC
#if 1
#define HAVE_ECC

/* Manually define enabled curves */
//#define ECC_USER_CURVES

#ifdef ECC_USER_CURVES
/* Manual Curve Selection */
// #define HAVE_ECC192
// #define HAVE_ECC224
#undef NO_ECC256
    // #define HAVE_ECC384
    // #define HAVE_ECC521
#endif

/* Fixed point cache (speeds repeated operations against same private key) */
// #define FP_ECC
#ifdef FP_ECC
/* Bits / Entries */
#define FP_ENTRIES 2
#define FP_LUT 4
#endif

/* Optional ECC calculation method */
/* Note: doubles heap usage, but slightly faster */
#define ECC_SHAMIR

/* Reduces heap usage, but slower */
#define ECC_TIMING_RESISTANT

/* secp256k1 for the firmware's signing keys (src/core/k1key.c), from SOS's own patch to ecc.c
   (src/tls/patches/wolfssl-ecc-k1.patch), which keeps it out of TLS and certificates. Never
   WOLFSSL_CUSTOM_CURVES or HAVE_ECC_KOBLITZ: those don't (docs/design/signing.md section 4). */
#if SOS_HAVE_FILES
#define SOS_ECC_SECP256K1
#endif

/* Compressed ECC Key Support */
// #define HAVE_COMP_KEY

/* Use alternate ECC size for ECC math */
#ifdef USE_FAST_MATH
/* MAX ECC BITS = ROUND8(MAX ECC) * 2 */
#if defined(NO_RSA) && defined(NO_DH)
/* Custom fastmath size if not using RSA/DH */
#define FP_MAX_BITS (256 * 2)
#else
/* use heap allocation for ECC points */
#define ALT_ECC_SIZE

    /* wolfSSL will compute the FP_MAX_BITS_ECC, but it can be overridden */
    // #define FP_MAX_BITS_ECC (256 * 2)
#endif

/* Speedups specific to curve */
#ifndef NO_ECC256
#define TFM_ECC256
#endif
#endif
#endif

/* AES */
#undef NO_AES
#if 1
#define HAVE_AES_CBC

/* GCM Method: GCM_TABLE_4BIT, GCM_SMALL, GCM_WORD32 or GCM_TABLE */
#define HAVE_AESGCM
#if 0 //TARGET_EMBEDDED
#define GCM_SMALL
#else
#define GCM_TABLE_4BIT
#endif

    // #define WOLFSSL_AES_DIRECT
    // #define HAVE_AES_ECB
    // #define WOLFSSL_AES_COUNTER
    // #define HAVE_AESCCM
#else
#define NO_AES
#endif

/* DES3 */
#undef NO_DES3
#if 0
#else
#define NO_DES3
#endif

/* ChaCha20 / Poly1305 */
#undef HAVE_CHACHA
#undef HAVE_POLY1305
#if 1
#define HAVE_CHACHA
#define HAVE_POLY1305

/* Needed for Poly1305 */
#define HAVE_ONE_TIME_AUTH
#endif

/* WireGuard's hash, and its cookies' cipher (src/net/wg_proto.c). */
#if SOS_HAVE_WIREGUARD
#define HAVE_BLAKE2
#define HAVE_BLAKE2S
#define HAVE_XCHACHA
#endif

/* Ed25519 / Curve25519 */
#undef HAVE_CURVE25519
#undef HAVE_ED25519
#if 1
#define HAVE_CURVE25519
#define HAVE_ED25519 /* ED25519 Requires SHA512 */
#define HAVE_ED25519_KEY_IMPORT
#define HAVE_ED25519_KEY_EXPORT
#define HAVE_ED25519_MAKE_KEY
#define WOLFSSL_ED25519_STREAMING_VERIFY

/* The field arithmetic is wolfSSL's Thumb-2 assembly (thumb2-curve25519_c.c, WOLFSSL_ARMASM
   on the files CMakeLists.txt lists; #219), not fe_operations.c's C code nor the small code.
   wolfSSL blinds Curve25519 only in the C code (WOLFSSL_CURVE25519_BLINDING, which adds an RNG
   to curve25519_key; the assembly's ladder is constant time and has no blinding). Every file
   must agree on the key's layout, and settings.h would leave blinding on in the files without
   WOLFSSL_ARMASM (selftest.c, wolfSSH, internal.c), so it is off for all of them here. With it
   off, X25519 keys are made with Ed25519's base point multiplication
   (WOLFSSL_CURVE25519_USE_ED25519, settings.h). */
#define NO_CURVE25519_BLINDING

    /* Optionally use small math (less flash usage, but much slower) */
#if 0
#define CURVED25519_SMALL
#endif
#endif

/* Ed448 / Curve448: off. TLS offers only X25519 and P-256 (src/tls/tls.c), no trusted chain is
 * signed with Ed448, and wolfSSH would use Ed448 only for ML-DSA composite host keys (no ML-DSA
 * here). Saves about 95 KB of flash. */
#undef HAVE_CURVE448
#undef HAVE_ED448
#if 0
#define HAVE_CURVE448
#define HAVE_ED448 /* ED448 Requires SHA512 */
#define WOLFSSL_SHAKE256

/* Optionally use small math (less flash usage, but much slower) */
#if 0
#define CURVED448_SMALL
#endif
#endif
/* ------------------------------------------------------------------------- */
/* Hashing */
/* ------------------------------------------------------------------------- */
/* Sha. SHA-1 stays compiled: `sha1sum` and Lua's sos.hash offer it, and wolfSSL hashes
   certificate key IDs with it. Certificates signed with SHA-1 aren't issued by public CAs any
   more; TLS 1.3 handshake signatures never use it, and TLS 1.2's are neither offered nor taken
   with it here (NO_OLD_TLS without WOLFSSL_ALLOW_TLS_SHA1; #499, audit F132). */
#undef NO_SHA
#if 1
    /* 1k smaller, but 25% slower */
    // #define USE_SLOW_SHA
#else
#define NO_SHA
#endif

/* Sha256 */
#undef NO_SHA256
#if 1
/* not unrolled - ~2k smaller and ~25% slower */
// #define USE_SLOW_SHA256

/* Sha224 */
#if 0
#define WOLFSSL_SHA224
#endif
#else
#define NO_SHA256
#endif

/* Sha512 */
#undef WOLFSSL_SHA512
#if 1
#define WOLFSSL_SHA512

    /* Sha384 */
#undef WOLFSSL_SHA384
#if 1
#define WOLFSSL_SHA384
#endif

    /* over twice as small, but 50% slower */
    //#define USE_SLOW_SHA512
#endif

/* Sha3 */
#undef WOLFSSL_SHA3
#if 1
#define WOLFSSL_SHA3
#endif

/* MD5 */
#undef NO_MD5
#if 0

#else
#define NO_MD5
#endif

/* HKDF */
#undef HAVE_HKDF
#if 1
#define HAVE_HKDF
#endif

/* CMAC */
#undef WOLFSSL_CMAC
#if 1 /* AES-SIV for NTS */
#define WOLFSSL_CMAC
#endif

/* ------------------------------------------------------------------------- */
/* Benchmark / Test */
/* ------------------------------------------------------------------------- */
#ifdef TARGET_EMBEDDED
/* Use reduced benchmark / test sizes */
#define BENCH_EMBEDDED
#endif

/* Use test buffers from array (not filesystem) */
#ifndef NO_FILESYSTEM
#define USE_CERT_BUFFERS_256
#define USE_CERT_BUFFERS_2048
#endif

    /* ------------------------------------------------------------------------- */
    /* Debugging */
    /* ------------------------------------------------------------------------- */

#undef DEBUG_WOLFSSL
#undef NO_ERROR_STRINGS
#ifdef SOS_WOLF_DEBUG
#define DEBUG_WOLFSSL
#define DEBUG_WOLFSSH
#define DEBUG_MLKEM
#else
/* wolfSSL's table of error texts stays out (about 20 KB). src/tls/tls.c has its own wording
 * for the errors a person meets and reports the rest by number. A debug build keeps the
 * table, since wolfSSL's own log lines use it. */
#define NO_ERROR_STRINGS
#endif

/* ------------------------------------------------------------------------- */
/* Memory */
/* ------------------------------------------------------------------------- */

/* Override Memory API's */
#if 0
#define XMALLOC_OVERRIDE

    /* prototypes for user heap override functions */
    /* Note: Realloc only required for normal math */
#include <stddef.h> /* for size_t */
    extern void *myMalloc(size_t n, void* heap, int type);
    extern void myFree(void *p, void* heap, int type);
    extern void *myRealloc(void *p, size_t n, void* heap, int type);

#define XMALLOC(n, h, t) myMalloc(n, h, t)
#define XFREE(p, h, t) myFree(p, h, t)
#define XREALLOC(p, n, h, t) myRealloc(p, n, h, t)
#endif

#if 0
    /* Static memory requires fast math */
#define WOLFSSL_STATIC_MEMORY

    /* Disable fallback malloc/free */
#define WOLFSSL_NO_MALLOC
#if 1
#define WOLFSSL_MALLOC_CHECK /* trap malloc failure */
#endif
#endif

/* Memory callbacks */
#if 1 /* SOS: wolfSSL_SetAllocators() for heap accounting (src/tls/tls.c) */
#undef USE_WOLFSSL_MEMORY
#define USE_WOLFSSL_MEMORY

    /* Use this to measure / print heap usage */
#if 0
#define WOLFSSL_TRACK_MEMORY
#define WOLFSSL_DEBUG_MEMORY
#endif
#else
#ifndef WOLFSSL_STATIC_MEMORY
#define NO_WOLFSSL_MEMORY
    /* Otherwise we will use stdlib malloc, free and realloc */
#endif
#endif

/* ------------------------------------------------------------------------- */
/* Port */
/* ------------------------------------------------------------------------- */

/* Override Current Time */
#if 0
    /* Allows custom "custom_time()" function to be used for benchmark */
#define WOLFSSL_USER_CURRTIME
#define WOLFSSL_GMTIME
#define USER_TICKS
    extern unsigned long my_time(unsigned long* timer);
#define XTIME my_time
#endif

/* ------------------------------------------------------------------------- */
/* RNG */
/* ------------------------------------------------------------------------- */

/* Choose RNG method */
#if 0
/* Custom Seed Source */
        /* Size of returned HW RNG value */
//#define CUSTOM_RAND_TYPE unsigned int
unsigned long get_rand_32(void);
#undef CUSTOM_RAND_GENERATE
#define CUSTOM_RAND_GENERATE get_rand_32
#endif

/* wolfCrypt's Hash-DRBG (SP 800-90A, SHA-256) for every WC_RNG: keys and nonces come from a
 * cryptographic generator, and so does every other random value SOS sends: an NTS request's
 * fields (src/time/nts.c, through core/random.h) and lwIP's ids and ports (LWIP_RAND, a
 * keystream keyed from a DRBG: src/net/netrand.h).
 *
 * Their seeds (#936): wolfCrypt asks sos_rng_seed() (src/core/rngmaster_board.c) for a seed
 * whenever a WC_RNG is made or reseeded. One master DRBG on core 0 is seeded from the RP2350's
 * raw TRNG samples (src/core/trng_raw.h), the noise the boot's trng check tests, and every other
 * DRBG draws its seed from the master; core/rngmaster.h has the rules. pico_rand (which mixes
 * the TRNG with other sources) seeds the master only when the trng check fails at boot, and
 * then no key is made until a TRNG reseed works.
 *
 * ENTROPY_SCALE_FACTOR 4: a seed of 4 bits per bit of security, 128 bytes (plus the nonce) for
 * the DRBG's 256 bits. Raw ring-oscillator samples carry less than one bit of entropy each;
 * the factor asks for at least 0.25 bit per sample, and the trng check (and the entropy
 * measurement, docs/design/health.md) is what says that holds. */
#undef WC_NO_HASHDRBG
#undef CUSTOM_RAND_GENERATE_BLOCK
#undef HAVE_HASHDRBG
#define HAVE_HASHDRBG
#undef ENTROPY_SCALE_FACTOR
#define ENTROPY_SCALE_FACTOR 4
int sos_rng_seed(unsigned char *output, unsigned int sz);
#define CUSTOM_RAND_GENERATE_SEED sos_rng_seed


/* ------------------------------------------------------------------------- */
/* Custom Standard Lib */
/* ------------------------------------------------------------------------- */
/* Allows override of all standard library functions */
#undef STRING_USER
#if 0
#define STRING_USER

#include <string.h>

#define USE_WOLF_STRSEP
#define XSTRSEP(s1, d) wc_strsep((s1), (d))

#define USE_WOLF_STRTOK
#define XSTRTOK(s1, d, ptr) wc_strtok((s1), (d), (ptr))

#define XSTRNSTR(s1, s2, n) mystrnstr((s1), (s2), (n))

#define XMEMCPY(d, s, l) memcpy((d), (s), (l))
#define XMEMSET(b, c, l) memset((b), (c), (l))
#define XMEMCMP(s1, s2, n) memcmp((s1), (s2), (n))
#define XMEMMOVE(d, s, l) memmove((d), (s), (l))

#define XSTRLEN(s1) strlen((s1))
#define XSTRNCPY(s1, s2, n) strncpy((s1), (s2), (n))
#define XSTRSTR(s1, s2) strstr((s1), (s2))

#define XSTRNCMP(s1, s2, n) strncmp((s1), (s2), (n))
#define XSTRNCAT(s1, s2, n) strncat((s1), (s2), (n))
#define XSTRNCASECMP(s1, s2, n) strncasecmp((s1), (s2), (n))

#define XSNPRINTF snprintf
#endif

    /* ------------------------------------------------------------------------- */
    /* Enable Features */
    /* ------------------------------------------------------------------------- */

#define WOLFSSL_TLS13
#define WOLFSSL_OLD_PRIME_CHECK /* Use faster DH prime checking */
#define HAVE_TLS_EXTENSIONS
#define HAVE_SUPPORTED_CURVES
#define WOLFSSL_BASE64_ENCODE

#define WOLFSSL_KEY_GEN /* For RSA Key gen only */
// #define KEEP_PEER_CERT
// SOS: the verify callback also sees the accepted leaf certificate (src/tls/tls.c note_leaf():
// its names and dates for sos.http's tls.cert); the verdict stays wolfSSL's.
#define WOLFSSL_ALWAYS_VERIFY_CB
// SOS: a CA certificate in the server's chain that no trusted certificate signs is skipped, not
// fatal, and never trusted (wolfSSL doesn't add it as a signer); the server's own certificate
// must still verify up to a trusted root through the others. For a server that sends a root as
// cross-signed by an older one (imap.gmail.com: GTS Root R4 issued by GlobalSign Root CA), so
// trusting GTS Root R4 alone is enough, as in OpenSSL and browsers. tls.c's note_untrusted()
// names the root from the highest certificate sent, since the failure now comes at the leaf.
#define WOLFSSL_ALT_CERT_CHAINS
// A root loaded as trusted isn't asked to verify its own signature (unless it names another key as
// its issuer's): it is trusted because it is in
// the image or the approved file, and every connection loads them all, before the handshake and
// with no yield (5.9.6 began to check: 16 ms for an RSA-4096 root, 1.4 s for a P-521 one).
#define WOLFSSL_CA_NO_SELF_SIG_VERIFY
// SOS: the most certificates a server's chain may hold: wolfSSL's own default (internal.h sets it
// only if unset), defined here so tls.c's note_untrusted() reads the same bound wolfSSL sizes the
// verify callback's certs[] with.
#define MAX_CHAIN_DEPTH 9
// #define HAVE_COMP_KEY

/* TLS Session Cache */
#if 0
#define SMALL_SESSION_CACHE
#else
#define NO_SESSION_CACHE
#endif

/* ------------------------------------------------------------------------- */
/* Disable Features */
/* ------------------------------------------------------------------------- */
// #define NO_WOLFSSL_SERVER
// #define NO_WOLFSSL_CLIENT
// #define NO_CRYPT_TEST
// #define NO_CRYPT_BENCHMARK
// #define WOLFCRYPT_ONLY

/* do not warm when file is included to be built and not required to be */
#define WOLFSSL_IGNORE_FILE_WARN

    /* In-lining of misc.c functions */
    /* If defined, must include wolfcrypt/src/misc.c in build */
    /* Slower, but about 1k smaller */
    // #define NO_INLINE

#ifdef TARGET_EMBEDDED
#define NO_FILESYSTEM
#define NO_WRITEV
#define NO_MAIN_DRIVER
#define NO_DEV_RANDOM
#endif

#define NO_OLD_TLS
#define NO_PSK

#define NO_DSA
#define NO_RC4
#define NO_MD4
#define NO_PWDBASED
    // #define NO_CODING
    // #define NO_ASN_TIME
    // #define NO_CERTS
    // #define NO_SIG_WRAPPER

/* Either would put secp256k1 in TLS's hello, and let a certificate bring curve parameters of its own. */
#if defined(WOLFSSL_CUSTOM_CURVES) || defined(HAVE_ECC_KOBLITZ)
#error "secp256k1 comes from SOS's patch alone (docs/design/signing.md section 4)"
#endif

#ifdef __cplusplus
}
#endif

#endif /* WOLFSSL_USER_SETTINGS_H */

