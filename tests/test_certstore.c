// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/tls/certstore.c (`tls roots approve` and the approved /certs/roots.pem),
// with wolfSSL built with the firmware's settings (tests/wolfssh_host), over the fixtures in
// tests/data/certs (tools/make-cert-fixtures.sh). The card holds one file, on the file layer's
// card in memory (src/fs/fs_mem.c).
// #489: a certificate that isn't a CA is refused by approve, skipped by certstore_load(), and
// never vouches for a leaf it signed.

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/config.h"
#include "core/settings.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "time/timesync.h"
#include "tls/certadd.h"
#include "tls/certbundle.h"
#include "tls/certstore.h"
#include "tls/trust.h"
#include "test.h"
#include "shell_nth_stub.h"
#include "cert_tags.h"

// --- the card: CERTSTORE_FILE, or nothing ----------------------------------------------------
// certstore.c reads it through the file layer, here over its card in memory (src/fs/fs_mem.c),
// as the firmware's reads it through FatFs. card_file holds what was last put, for pin_as_is()
// and load().

static uint8_t card_file[CERTSTORE_FILE_MAX + 1];
static size_t card_len;

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

// The opens of CERTSTORE_FILE that found it: certstore.c closes each before it returns, and a
// failed open (no file) has nothing to close, so they are the backend's closes.
static unsigned card_opens(void) {
    return fs_mem_calls(FS_MEM_CLOSE);
}

// The card file's bytes: the first `len` of card_file.
static void card_write(size_t len) {
    card_len = len;
    CHECK_EQ(fs_mem_put(CERTSTORE_FILE, card_file, card_len), FS_OK);
}

static void card_remove(void) {
    CHECK_EQ(fs_remove(&FS_CONSOLE, CERTSTORE_FILE), FS_OK);
}

// The card file: these fixtures' PEM, one after the other.
static void card_put(const char *const *names) {
    size_t len = 0;
    for (; *names; names++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.pem", CERTS_DIR, *names);
        FILE *f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "can't open %s\n", path);
            exit(1);
        }
        len += fread(card_file + len, 1, sizeof(card_file) - len, f);
        fclose(f);
    }
    card_write(len);
}

// --- firmware neighbours -----------------------------------------------------------------------

static sos_config_t config;
sos_config_t *settings(void) {
    return &config;
}

bool settings_save(void) {
    return true;
}

const char *settings_save_refused(void) {
    return NULL;
}

static bool clock_set = true;
bool timesync_clock_set(void) {
    return clock_set;
}

static char logged[1024];
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n, fmt, ap);
    va_end(ap);
    n = strlen(logged);
    if (n < sizeof(logged) - 1)
        strcat(logged, "\n");
}

void certadd_command(shell_t *sh, char *args) {
    (void)sh;
    (void)args;
}

// --- the shell: output collected, one pending question -----------------------------------------

static char out[16384];
static bool job_failed;
static shell_answer_fn asked;

static void out_add(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    out_add(fmt, ap);
    va_end(ap);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    out_add(fmt, ap);
    va_end(ap);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    job_failed = true;
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)prompt;
    (void)secret;
    (void)arg;
    asked = answer;
    sh->ask.fn = answer;                // what shell_question_pending() sees (question.c)
}

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh, sh2;                 // two root shells: two consoles

// `tls roots approve`, answered "yes" if it asks.
static void approve(void) {
    out[0] = '\0';
    job_failed = false;
    asked = NULL;
    char args[] = "approve";
    certstore_command(&sh, args);
    if (asked) {
        char yes[] = "yes";
        sh.ask.fn = NULL;               // the question is closed when it is answered
        asked(&sh, yes, NULL);
    }
}

static bool approved(void) {
    static const uint8_t zero[CONFIG_CERTS_HASH_LEN];
    return memcmp(config.certs_hash, zero, sizeof(zero)) != 0;
}

// Pin the card file as it is, the way an approval before #489 would have.
static void pin_as_is(void) {
    uint8_t h[32];
    wc_Sha256Hash(card_file, (word32)card_len, h);
    memcpy(config.certs_hash, h, CONFIG_CERTS_HASH_LEN);
}

// --- certificates ------------------------------------------------------------------------------

typedef struct {
    uint8_t der[4096];
    size_t len;
} cert_t;

static cert_t load(const char *name) {
    const char *names[] = {name, NULL};
    card_put(names);
    card_remove();
    static uint8_t der[16384];
    certbundle_cert_t certs[1];
    const char *why = NULL;
    cert_t c = {.len = 0};
    if (certbundle_parse(card_file, card_len, der, sizeof(der), certs, 1, &why) != 1 ||
        certs[0].len > sizeof(c.der)) {
        fprintf(stderr, "%s: %s\n", name, why ? why : "too big");
        exit(1);
    }
    memcpy(c.der, der + certs[0].off, certs[0].len);
    c.len = certs[0].len;
    return c;
}

static cert_t root_a, inter_a, dev_n, evil_n, ku_n;

// wolfSSL's verdict on `cert` with the CAs certstore_load() put in a new context.
static int verify_with_card(const cert_t *cert, unsigned *loaded) {
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (!ctx)
        return -1;
    *loaded = certstore_load(ctx, false);
    WOLFSSL_CERT_MANAGER *cm = wolfSSL_CTX_GetCertManager(ctx);
    int r = wolfSSL_CertManagerVerifyBuffer(cm, cert->der, (long)cert->len, WOLFSSL_FILETYPE_ASN1);
    wolfSSL_CTX_free(ctx);
    return r;
}

// --- tests -------------------------------------------------------------------------------------

TEST(is_ca) {
    CHECK(tls_root_is_ca(root_a.der, root_a.len));
    CHECK(tls_root_is_ca(inter_a.der, inter_a.len));
    CHECK(!tls_root_is_ca(dev_n.der, dev_n.len));       // CA:FALSE
    CHECK(!tls_root_is_ca(evil_n.der, evil_n.len));
    CHECK(!tls_root_is_ca(ku_n.der, ku_n.len));         // CA:TRUE, key usage without keyCertSign
    static const uint8_t junk[] = {0x30, 0x03, 0x02, 0x01, 0x05};
    CHECK(!tls_root_is_ca(junk, sizeof(junk)));
}

TEST(load_root_refuses_non_ca) {
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    CHECK(ctx != NULL);
    CHECK_EQ(tls_load_root(ctx, dev_n.der, dev_n.len), NOT_CA_ERROR);
    CHECK_EQ(tls_load_root(ctx, ku_n.der, ku_n.len), NOT_CA_ERROR);
    static const uint8_t junk[] = {0x30, 0x03, 0x02, 0x01, 0x05};
    int r = tls_load_root(ctx, junk, sizeof(junk));
    CHECK(r != WOLFSSL_SUCCESS && r != NOT_CA_ERROR);   // unparsable isn't "not a CA"
    WOLFSSL_CERT_MANAGER *cm = wolfSSL_CTX_GetCertManager(ctx);
    CHECK(wolfSSL_CertManagerVerifyBuffer(cm, evil_n.der, (long)evil_n.len,
                                          WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS);
    CHECK_EQ(tls_load_root(ctx, root_a.der, root_a.len), WOLFSSL_SUCCESS);
    CHECK_EQ(wolfSSL_CertManagerVerifyBuffer(cm, inter_a.der, (long)inter_a.len,
                                             WOLFSSL_FILETYPE_ASN1), WOLFSSL_SUCCESS);
    wolfSSL_CTX_free(ctx);
}

TEST(approve_ca_file) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    approve();
    CHECK(!job_failed);
    CHECK(strstr(out, "approved: TLS uses these roots") != NULL);
    CHECK(approved());
    unsigned loaded = 0;
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 2);
}

// One question at a time (users.md §8.1): the hash of the file listed waits for the 'yes', so
// while one root shell's question is open a second root shell's `approve` is refused, saying who
// has it, and its answer approves the file the first listed.
TEST(a_second_approve_is_refused_while_the_first_is_asking) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", NULL};
    card_put(names);
    out[0] = '\0';
    job_failed = false;
    asked = NULL;
    char args[] = "approve";
    certstore_command(&sh, args);
    CHECK(asked != NULL && sh.ask.fn == asked);
    shell_answer_fn first = asked;
    out[0] = '\0';
    char args2[] = "approve";
    certstore_command(&sh2, args2);
    CHECK(strstr(out, "tls roots approve: busy: console has a question open: try again when it "
                      "is answered\n") != NULL);
    CHECK(job_failed);
    CHECK(sh2.ask.fn == NULL && sh.ask.fn == first);
    CHECK(!approved());
    // Answered: nothing is held. Dropped unanswered (Ctrl-C, the session ended): nothing either.
    char yes[] = "yes";
    sh.ask.fn = NULL;
    first(&sh, yes, NULL);
    CHECK(approved());
    job_failed = false;
    out[0] = '\0';
    certstore_command(&sh2, args2);
    CHECK(!job_failed && strstr(out, "busy") == NULL);
    sh2.ask.fn = NULL;
    out[0] = '\0';
    certstore_command(&sh, args);
    CHECK(strstr(out, "busy") == NULL);
    sh.ask.fn = NULL;
    asked = NULL;
}

TEST(approve_refuses_device_cert) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", "dev_n", NULL};
    card_put(names);
    approve();
    CHECK(job_failed);
    CHECK(asked == NULL);                               // never asked
    CHECK(!approved());
    CHECK(strstr(out, "NOT A CA") != NULL);
    CHECK(strstr(out, "not a CA certificate: it can't be a root") != NULL);
    CHECK(strstr(out, "1 certificate(s) are not CAs: not approved") != NULL);
}

TEST(approve_refuses_no_keycertsign) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"ku_n", NULL};
    card_put(names);
    approve();
    CHECK(job_failed);
    CHECK(!approved());
    CHECK(strstr(out, "not CAs: not approved") != NULL);
}

// #1145: a root with serial number 0 is listed by name, approved and loaded like the others.
TEST(approve_serial_zero_root) {
    cert_t leaf_z = load("leaf_z");                     // before the card file: load() uses it
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", "root_z", NULL};
    card_put(names);
    approve();
    CHECK(!job_failed);
    CHECK(strstr(out, "SOS Test Root Z") != NULL);
    CHECK(strstr(out, "can't parse") == NULL);
    CHECK(strstr(out, "TLS can't use this one") == NULL);
    CHECK(approved());
    logged[0] = '\0';
    unsigned loaded = 0;
    CHECK_EQ(verify_with_card(&leaf_z, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 2);
    CHECK(strstr(logged, "skipped") == NULL);
}

// A file approved before #489, holding a device's certificate: the CA in it still loads, the
// device's certificate doesn't, and a leaf it signed for another name doesn't verify.
TEST(load_skips_device_cert_approved_before) {
    const char *names[] = {"root_a", "dev_n", NULL};
    card_put(names);
    pin_as_is();
    logged[0] = '\0';
    unsigned loaded = 0;
    CHECK(verify_with_card(&evil_n, &loaded) != WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 1);
    CHECK(strstr(logged, "1 certificate(s) in " CERTSTORE_FILE " skipped (no. 2: not a CA certificate)") != NULL);
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);  // root A still works

    // Logged once, not per connection.
    logged[0] = '\0';
    CHECK(verify_with_card(&evil_n, &loaded) != WOLFSSL_SUCCESS);
    CHECK(strstr(logged, "skipped") == NULL);
}

// #487: approve names why a root can't be used; one that expired after approval is skipped
// and logged, and the rest still load.
TEST(approve_names_expired) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"expired_a", NULL};
    card_put(names);
    approve();
    CHECK(job_failed);
    CHECK(!approved());
    CHECK(strstr(out, "EXPIRED 2001-01-01") != NULL);
    CHECK(strstr(out, "(TLS can't use this one: expired)") != NULL);
    CHECK(strstr(out, "unsupported key type") == NULL);
    CHECK(strstr(out, "none of them can be used by TLS: not approved") != NULL);
}

TEST(approve_clock_not_set) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", "expired_a", NULL};
    card_put(names);
    clock_set = false;
    approve();
    clock_set = true;
    CHECK(!job_failed);
    CHECK(approved());
    CHECK(strstr(out, "note: the clock isn't set, so these dates weren't checked") != NULL);
}

TEST(load_skips_expired) {
    const char *names[] = {"root_a", "expired_a", NULL};
    card_put(names);
    pin_as_is();
    logged[0] = '\0';
    unsigned loaded = 0;
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 1);
    CHECK(strstr(logged, "1 certificate(s) in " CERTSTORE_FILE " skipped (no. 2: expired)") !=
          NULL);
}

// sos.tls.roots() in a loop: the approved file is read, hashed and parsed once, until its size,
// timestamp, the pinned hash, the card or the clock's state changes (#520).
TEST(info_is_cached_until_something_changes) {
    const char *names[] = {"root_a", NULL};
    card_put(names);
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    approve();
    CHECK(approved());
    clock_set = true;
    certstore_info_t first, again;
    unsigned before = card_opens();
    certstore_info(&first);
    CHECK(first.used && first.count == 1 && first.why == NULL);
    CHECK_EQ(card_opens(), before + 1);
    for (int i = 0; i < 10; i++)
        certstore_info(&again);
    CHECK_EQ(card_opens(), before + 1);                   // read once
    CHECK(!strcmp(again.state, first.state) && again.count == first.count && again.used);
    // Each change reads it again, once.
    int64_t mtime = 1735689600;                          // rewritten in place, same size
    CHECK_EQ(fs_set_times(&FS_CONSOLE, CERTSTORE_FILE, mtime), FS_OK);
    certstore_info(&again);
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 2);
    fs_mem_card_change(true);                            // another card (or the same, again)
    certstore_info(&again);
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 3);
    clock_set = false;                                   // the roots' dates stop counting
    certstore_info(&again);
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 4);
    clock_set = true;
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 5);
    // The file grows (another certificate appended) without a new approval: changed, and then
    // cached so.
    const char *two[] = {"root_a", "inter_a", NULL};
    card_put(two);
    certstore_info(&again);
    CHECK(!again.used && again.why && !strcmp(again.why, "SHA-256 differs; re-approve it on the console"));
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 6);
    // Approved again: a new pinned hash, read again; then cached.
    approve();
    before = card_opens();
    certstore_info(&again);
    CHECK(again.used && again.count == 2);
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 1);
    // No file: nothing cached, nothing read.
    card_remove();
    certstore_info(&again);
    CHECK(!again.used);
    CHECK_EQ(card_opens(), before + 1);
    card_write(card_len);
}

// The file is read through the file layer: each read gives its handle back on every way out, so
// more reads than the layer has handle records (FS_HANDLES) still find the file and word it the
// same way. A handle kept would make the last ones "can't open it (in use?)".
TEST(reads_give_their_handles_back) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    card_write(0);
    for (int i = 0; i <= FS_HANDLES; i++)
        approve();
    CHECK(job_failed);
    CHECK(strstr(out, CERTSTORE_FILE ": empty\n") != NULL);
    card_write(CERTSTORE_FILE_MAX + 1);                 // only its size is looked at
    for (int i = 0; i <= FS_HANDLES; i++)
        approve();
    CHECK(job_failed);
    CHECK(strstr(out, CERTSTORE_FILE ": larger than 64 KB\n") != NULL);
    const char *names[] = {"root_a", NULL};
    card_put(names);
    for (int i = 0; i <= FS_HANDLES; i++)
        approve();
    CHECK(!job_failed);
    CHECK(strstr(out, "approved: TLS uses these roots") != NULL);
    for (int i = 0; i <= FS_HANDLES; i++)
        CHECK_EQ(certstore_setup_cost(), card_len);     // a stat holds no handle either
}

// A file where the file's directory should be: no file, as a missing one (FatFs says FS_NOPATH,
// ext4 FS_NOTDIR, #1268). Not approved, there are no extra roots, rather than a file that
// isn't approved; approve says there is no file.
TEST(a_file_on_the_way_is_no_file) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    card_write(0);
    card_remove();
    CHECK_EQ(fs_remove(&FS_CONSOLE, CARD_TLS_DIR), FS_OK);
    CHECK_EQ(fs_mem_put(CARD_TLS_DIR, "x", 1), FS_OK);
    uint8_t *buf = NULL;
    size_t len = 0;
    const char *why = NULL;
    CHECK_EQ(certstore_add_base(&buf, &len, &why), CERTSTORE_BASE_NONE);
    CHECK(buf == NULL);
    CHECK_EQ(certstore_setup_cost(), 0);
    approve();
    CHECK(job_failed);
    CHECK(strstr(out, CERTSTORE_FILE ": no such file\n") != NULL);
    CHECK_EQ(fs_remove(&FS_CONSOLE, CARD_TLS_DIR), FS_OK);
}

int main(void) {
    wolfSSL_Init();
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));    // the layer reaches this card
    sh.io = &io_console;
    sh2.io = &io_console;
    nth_bind(&sh);
    nth_bind(&sh2);
    root_a = load("root_a");
    inter_a = load("inter_a");
    dev_n = load("dev_n");
    evil_n = load("evil_n");
    ku_n = load("ku_n");
    RUN(is_ca);
    RUN(load_root_refuses_non_ca);
    RUN(approve_ca_file);
    RUN(a_second_approve_is_refused_while_the_first_is_asking);
    RUN(approve_refuses_device_cert);
    RUN(approve_refuses_no_keycertsign);
    RUN(approve_serial_zero_root);
    RUN(load_skips_device_cert_approved_before);
    RUN(approve_names_expired);
    RUN(approve_clock_not_set);
    RUN(load_skips_expired);
    RUN(info_is_cached_until_something_changes);
    RUN(reads_give_their_handles_back);
    RUN(a_file_on_the_way_is_no_file);
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
