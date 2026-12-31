// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For the tests of `verify`, `signkey` and `sign`: a shell, a board (its running image and boot key
// slots), keys as OpenSSL writes them, and images signed with them. No key is kept: each run makes
// its own.

#ifndef SIGN_FIXTURE_H
#define SIGN_FIXTURE_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "pico/stdlib.h"

#include "core/bootkey.h"
#include "core/health.h"
#include "core/k1key.h"
#include "core/keyfile.h"
#include "core/log.h"
#include "core/otpread.h"
#include "core/slot.h"
#include "core/statecheck.h"
#include "core/updimg.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "msan_openssl.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "test.h"

#define IMG_MAX (0x400000 + 4096)
#include "updimg_make.h"

#define PICO "pico2_w/adalogger/1"
#define PLUS "pimoroni_pico_plus2_w_rp2350/adalogger/1"

// --- the board -----------------------------------------------------------------------------------

static _Alignas(4) uint8_t running[16384];
static size_t running_len;
static bootkey_otp_t otp;
static bool otp_unreadable, secure_boot;
static const char *own_record = "SOS-UPDATE=" PLUS;
static uint8_t dev_hash[32];

const uint8_t *slot_running_image(uintptr_t alias, size_t *n) {
    CHECK_EQ(alias, 0x10000000u);
    *n = running_len;
    return running;
}
const char *slot_update_record(void) { return own_record; }
bool otpread_bootkeys(bootkey_otp_t *out) {
    *out = otp;
    return !otp_unreadable;
}
void otpread_status(otpread_status_t *st) {
    memset(st, 0, sizeof(*st));
    st->secure_boot = secure_boot;
}
unsigned statecheck_dev_key(const uint8_t hash[BOOTKEY_HASH_LEN]) {
    return !memcmp(hash, dev_hash, 32);
}
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

static const char *unhealthy;           // the health check that fails, for the keys' gate
const char *health_keys_ready(uint32_t gates) {
    CHECK_EQ(gates, HEALTH_GATE_KEYS);
    return unhealthy;
}
static bool card_encrypted;
void sdcard_health_state(sdcard_health_t *s) {
    memset(s, 0, sizeof(*s));
    s->mounted = true;
    s->encrypted = card_encrypted;
}

static uint64_t now_us;
uint64_t time_us_64(void) { return now_us += 3000; }

// --- the shell -----------------------------------------------------------------------------------

static char out[8192], err[2048], logged[1024];
static int holders, steps, cancel_at, swap_at, fails;
static void (*at_step)(int);
static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

files_hold_t files_hold(void) { return (files_hold_t)++holders; }
void files_release(files_hold_t hold) { (void)hold; holders--; }
bool files_card_changed(files_card_t c) { (void)c; return swap_at && steps >= swap_at; }
const fs_cred_t *files_cred(const shell_t *s) { (void)s; return &FS_ROOT; }
bool sdcard_mount(shell_t *s) { (void)s; return true; }

static void add(char *to, size_t cap, const char *p, size_t n) {
    size_t at = strlen(to);
    n = n < cap - 1 - at ? n : cap - 1 - at;
    memcpy(to + at, p, n);
    to[at + n] = '\0';
}
void shell_write(shell_t *s, const char *p, size_t n) { (void)s; add(out, sizeof(out), p, n); }
void shell_ewrite(shell_t *s, const char *p, size_t n) { (void)s; add(err, sizeof(err), p, n); }
#define PRINTF(name, to) void name(shell_t *s, const char *fmt, ...) { \
    char b[512]; va_list ap; (void)s; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap); \
    CHECK(strlen(b) < 256); add(to, sizeof(to), b, strlen(b)); }
PRINTF(shell_printf, out)
PRINTF(shell_eprintf, err)
void shell_log_change(const shell_t *s, const char *fmt, ...) {
    va_list ap;
    (void)s;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
}
void files_say(shell_t *s, int is_err, ...) {
    va_list ap;
    va_start(ap, is_err);
    for (const char *p; (p = va_arg(ap, const char *));)
        (is_err ? shell_ewrite : shell_write)(s, p, strlen(p));
    va_end(ap);
    (is_err ? shell_ewrite : shell_write)(s, "\n", 1);
}
bool shell_has_terminal(shell_t *s) { (void)s; return false; }     // so no progress line
bool shell_errors_kept(shell_t *sh) { (void)sh; return false; }
bool shell_output_piped(const shell_t *s) { (void)s; return false; }
unsigned shell_width(shell_t *s) { (void)s; return 80; }
void shell_term_ctl(shell_t *s, const char *seq) { (void)s; (void)seq; }
void files_part_exists(shell_t *s, const char *cmd, const char *part) {
    files_say(s, 1, cmd, ": ", part, ": exists (move or remove it)", NULL);
}
// files.c's three, as it does them (tests/test_files.c tests the real ones).
fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made) {
    fs_err_t e = fs_open(f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    return e == FS_OK ? fs_file_id(f, made) : e;
}
static bool is_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK && st.id.ino == made->ino && st.id.gen == made->gen;
}
const char *files_not_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    return is_made(who, path, made) ? NULL : "another file is in the temporary file's place";
}
bool files_remove_made(shell_t *to, const char *cmd, const fs_cred_t *who, const char *path,
                       const fs_id_t *made) {
    if (is_made(who, path, made)) {
        fs_remove(who, path);
        return true;
    }
    fs_stat_t st;
    if (fs_stat(who, path, &st) == FS_NOENT)
        shell_eprintf(to, "%s: %s: the temporary file is gone\n", cmd, path);
    else
        shell_eprintf(to, "%s: %s is left: another file is in the temporary file's place\n", cmd,
                      path);
    return false;
}
fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at) {
    *synced_at = 0;
    return fs_sync(f);
}
int shell_write_space(shell_t *s) { (void)s; return 1024; }
void shell_job_failed(shell_t *s) { (void)s; fails++; }
void shell_job_ready(shell_t *s) { (void)s; }
void shell_run_job(shell_t *s, shell_job_fn step, void *arg) {
    for (steps = 1; steps < 100000; steps++) {
        if (at_step)
            at_step(steps);
        bool stop = cancel_at && steps >= cancel_at;
        if (!step(s, arg, stop) || stop)
            return;
    }
    CHECK(!"the job never ended");
}

// Runs a typed line of a command in `table`: true if it didn't fail.
static bool run_in(const shell_cmd_t *table, const char *line) {
    char buf[SHELL_LINE_MAX + 1];
    words_t w;
    snprintf(buf, sizeof(buf), "%s", line);
    out[0] = err[0] = logged[0] = '\0';
    fails = 0;
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    CHECK(words_split(buf, &w) == NULL);
    const shell_cmd_t *c = table;
    while (c->name && strcmp(c->name, w.v[0]))
        c++;
    CHECK(c->name != NULL);
    c->runv(&sh, w.n, w.v);
    CHECK_EQ(holders, 0);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK(!fails == !err[0] || strstr(err, "warning") || out[0]);   // a failure says something
    return !fails;
}
#define SAYS(where, what) do { if (!strstr(where, what)) { printf("not said: %s\nin: %s\n", what, where); \
    CHECK(!"said"); } } while (0)
#define SILENT(where, what) CHECK(strstr(where, what) == NULL)

// --- keys and images -----------------------------------------------------------------------------

typedef struct {
    EVP_PKEY *pkey;
    uint8_t priv[32], pub[64], hash[32];
} tkey_t;

static size_t pem_of(EVP_PKEY *key, bool priv, char *to, size_t cap) {
    OPENSSL_BLOCK();
    BIO *b = BIO_new(BIO_s_mem());
    char *at;
    CHECK((priv ? PEM_write_bio_PrivateKey_traditional(b, key, NULL, NULL, 0, NULL, NULL)
                : PEM_write_bio_PUBKEY(b, key)) == 1);
    size_t n = (size_t)BIO_get_mem_data(b, &at);
    CHECK(n < cap);
    memcpy(to, at, n);
    OPENSSL_GAVE(to, n);
    BIO_free(b);
    return n;
}

__attribute__((unused)) static void put_key(const tkey_t *k, bool priv, const char *path, unsigned mode) {
    char pem[1024];
    CHECK_EQ(fs_mem_put(path, pem, pem_of(k->pkey, priv, pem, sizeof(pem))), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, path, mode), FS_OK);
}

__attribute__((unused)) static tkey_t make_key(void) {
    OPENSSL_BEGINS();
    tkey_t k = {.pkey = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "secp256k1")};
    OPENSSL_ENDS();
    char pem[1024];
    keyfile_t f;
    size_t n = pem_of(k.pkey, true, pem, sizeof(pem));
    CHECK_EQ(keyfile_parse((uint8_t *)pem, n, &f), KEYFILE_OK);
    memcpy(k.priv, f.priv, 32);
    memcpy(k.pub, f.pub, 64);
    CHECK_EQ(wc_Sha256Hash(k.pub, 64, k.hash), 0);
    return k;
}

// `of`'s private number with `with`'s public half.
__attribute__((unused)) static EVP_PKEY *mixed_key(const tkey_t *of, const tkey_t *with) {
    OPENSSL_BLOCK();
    uint8_t point[65] = {4};
    memcpy(point + 1, with->pub, 64);
    BIGNUM *d = BN_bin2bn(of->priv, 32, NULL);
    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    CHECK(OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "secp256k1", 0) == 1);
    CHECK(OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, d) == 1);
    CHECK(OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, point, 65) == 1);
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(bld);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    EVP_PKEY *key = NULL;
    CHECK(EVP_PKEY_fromdata_init(c) == 1 && EVP_PKEY_fromdata(c, &key, EVP_PKEY_KEYPAIR, params) == 1);
    EVP_PKEY_CTX_free(c);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    BN_free(d);
    return key;
}

// The image in img[], `len` bytes: with this record (NULL: none), and signed by `k` unless NULL.
static void build(uint32_t at, const tkey_t *k, unsigned loads, const char *record) {
    updimg_t u;
    uint8_t hash[32];
    make_image(at, k != NULL, loads);
    strcpy((char *)img + 1000, "SOS-VERSION=v9.8.7-test");
    if (record)
        sprintf((char *)img + 2000, "SOS-UPDATE=%s", record);
    CHECK_EQ(updimg_parse(img, img + len - UPDIMG_TAIL, len, IMG_MAX, &u), UPDIMG_OK);
    CHECK_EQ(wc_Sha256Hash(img, u.hashed, hash), 0);
    uint8_t *p = img + u.hashed;
    if (k) {
        memcpy(p + 4, k->pub, 64);
        CHECK_EQ(k1key_sign(k->priv, hash, p + 68), K1KEY_OK);
        p += 132;
    }
    memcpy(p + 4, hash, 32);
}

__attribute__((unused)) static void put_image(const char *path) {
    CHECK_EQ(fs_mem_put(path, img, len), FS_OK);
}

// The running firmware is signed by `k`, or unsigned.
static void run_firmware(const tkey_t *k) {
    build(8192, k, 2, PLUS);
    memcpy(running, img, len);
    running_len = len;
}

static void board_reset(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_mem_set_capacity(32u << 20);
    memset(&otp, 0, sizeof(otp));
    memset(dev_hash, 0xee, sizeof(dev_hash));
    otp_unreadable = secure_boot = false;
    own_record = "SOS-UPDATE=" PLUS;
    cancel_at = swap_at = 0;
    unhealthy = NULL;
    card_encrypted = true;
    at_step = NULL;
}

#endif
