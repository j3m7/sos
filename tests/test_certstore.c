// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/tls/certstore.c (`tls roots approve` and the approved /certs/roots.pem),
// with wolfSSL built with the firmware's settings (tests/wolfssh_host), over the fixtures in
// tests/data/certs (tools/make-cert-fixtures.sh). The card holds one file, on the file layer's
// card in memory (src/fs/fs_mem.c).
// #489: a certificate that isn't a CA is refused by approve, skipped by certstore_load(), and
// never vouches for a leaf it signed. Built twice: as on a Pico 2 W (no PSRAM pool) and, as
// test_certstore_psram, over a pool (core/psheap.c over a buffer, docs/design/psram.md §7 phase
// 3, #1163), where the file's buffer is HEAP_BULK's (the card layer takes PSRAM buffers, fs/fs.h).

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
#include "core/cryptoheap.h"
#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_CERTS_PSRAM
#include "core/psheap.h"
#endif
#include "core/flashop.h"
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
#include "../tools/host/mkconfig.h"     // the provisioning tool's copy of the file's limit

_Static_assert(MKCONFIG_ROOTS_MAX == CERTSTORE_FILE_MAX, "mkconfig takes what the board reads");
#include "test.h"
#include "shell_nth_stub.h"
#include "cert_tags.h"

// --- the card: CERTSTORE_FILE, or nothing ----------------------------------------------------
// certstore.c reads it through the file layer, here over its card in memory (src/fs/fs_mem.c),
// as the firmware's reads it over ext4. card_file holds what was last put, for pin_as_is()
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

// What a connection's admission counts in SRAM for a file of `len` bytes: none of it where the
// pool will hold it (heap_bulk_sram()), all of it on a board without one.
#if defined(SOS_CERTS_PSRAM)
#define SRAM_COST(len) ((void)(len), (size_t)0)
#else
#define SRAM_COST(len) (len)
#endif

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
    CHECK_EQ(fs_remove(&FS_ROOT, CERTSTORE_FILE), FS_OK);
}

// What the reads saw: how many, and the most of HEAP_CERTS in the pool as one started (the
// file's buffer is allocated before it is read).
static unsigned card_reads;
static size_t certs_in_pool;

static void on_card_call(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    (void)id;
    (void)size;
    if (op != FS_MEM_READ)
        return;
    card_reads++;
    size_t in_pool = heap_tag_used_in(HEAP_CERTS, HEAP_POOL_PSRAM);
    if (in_pool > certs_in_pool)
        certs_in_pool = in_pool;
}

static void reads_reset(void) {
    card_reads = 0;
    certs_in_pool = 0;
    fs_mem_watch(on_card_call);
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

// --- the PSRAM pool ----------------------------------------------------------------------------

#ifdef SOS_CERTS_PSRAM
#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give but about `left` bytes, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool_but(size_t left) {
    for (int i = 0; i < 64 && psheap_largest_free() > left; i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free() - left);
    CHECK(psheap_largest_free() <= left);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

// SRAM's free bytes as heaptag.c's reserve check sees them (core/heap.h's, weak there).
static size_t sram_free = SIZE_MAX;
size_t heap_free(void) {
    return sram_free;
}
#endif

// --- firmware neighbours -----------------------------------------------------------------------

static sos_config_t config;
#include "settings_stub.h"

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

// wolfSSL's allocations; the fail_at-th from now fails (0: none), counted as core/cryptoheap.c does.
static unsigned long fail_at, allocs;
static uint32_t refused;
uint32_t cryptoheap_refused(void) { return refused; }
static bool fails(void) {
    if (++allocs != fail_at)
        return false;
    refused++;
    return true;
}
static void *f_malloc(size_t n) { return fails() ? NULL : malloc(n); }
static void *f_realloc(void *p, size_t n) { return fails() ? NULL : realloc(p, n); }

static cert_t root_a, inter_a, dev_n, evil_n, ku_n;

static const char *unused;               // what the last certstore_load() said
static bool undated;

// wolfSSL's verdict on `cert` with the CAs certstore_load() put in a new context.
static int verify_with_card(const cert_t *cert, int *loaded) {
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (!ctx)
        return -1;
    undated = false;
    *loaded = certstore_load(ctx, false, &unused, &undated);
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

// Whichever of wolfSSL's allocations fails while the roots load, that's what the caller is told, not
// a file with one root fewer; and nothing is said of the root itself.
TEST(out_of_memory_while_the_roots_load) {
    const char *names[] = {"root_a", "root_b", NULL};
    cert_t root_b = load("root_b");
    const cert_t *const roots[] = {&root_a, &root_b};
    card_put(names);
    uint8_t h[32];
    wc_Sha256Hash(card_file, (word32)card_len, h);
    CHECK(!certstore_pin(h));
    CHECK_EQ(wolfSSL_SetAllocators(f_malloc, free, f_realloc), 0);
    unsigned short_of = 0, unhashed = 0, whole = 0;
    for (unsigned long k = 1; !whole; k++) {
        WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        CHECK(ctx != NULL);
        size_t held = heap_tag_used(HEAP_CERTS);
        allocs = 0;
        fail_at = k;
        int loaded = certstore_load(ctx, true, &unused, &undated);
        bool failed = allocs >= k;
        CHECK_EQ(heap_tag_used(HEAP_CERTS), held);
        if (failed && !loaded) {                // the file's hash, before any root: it isn't used
            CHECK(unused && !strcmp(unused, "out of memory"));
            unhashed++;
        } else if (failed) {                    // some failures wolfSSL can do without
            CHECK(loaded == MEMORY_E || loaded == 2);
            CHECK(unused == NULL);
            short_of += loaded == MEMORY_E;
        } else {
            CHECK_EQ(loaded, 2);
            CHECK(unused == NULL);
            whole++;
        }
        allocs = 0;
        fail_at = 0;
        wolfSSL_CTX_free(ctx);

        // The same from tls_trust_load(): both roots, or none and why.
        ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        const char *what = NULL;
        allocs = 0;
        fail_at = k;
        int r = tls_trust_load(ctx, NULL, 0, true, &what, &unused, &undated);
        fail_at = 0;
        WOLFSSL_CERT_MANAGER *cm = wolfSSL_CTX_GetCertManager(ctx);
        unsigned have = 0;
        for (int i = 0; i < 2; i++)
            have += wolfSSL_CertManagerVerifyBuffer(cm, roots[i]->der, (long)roots[i]->len,
                                                    WOLFSSL_FILETYPE_ASN1) == WOLFSSL_SUCCESS;
        if (r != WOLFSSL_SUCCESS) {
            CHECK_EQ(r, MEMORY_E);
            CHECK(what && !strcmp(what, "loading the trusted roots"));
        } else {
            CHECK_EQ(have, unused ? 0 : 2);
        }
        wolfSSL_CTX_free(ctx);
    }
    CHECK(short_of > 20);
    CHECK(unhashed > 0);
    CHECK_EQ(wolfSSL_SetAllocators(malloc, free, realloc), 0);
}

TEST(approve_ca_file) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    approve();
    CHECK(!job_failed);
    CHECK(strstr(out, "approved: TLS uses these roots") != NULL);
    CHECK(approved());
    int loaded = 0;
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
                      "is answered (or taken over: in 5:00 it has been idle for 5 minutes)\n") != NULL);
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
    out[0] = '\0';                              // while new firmware is on trial: why it isn't saved
    cant_save = "new firmware is on trial";
    char fg[] = "forget";
    certstore_command(&sh, fg);
    CHECK(strstr(out, "not saved: new firmware is on trial") != NULL);
    CHECK(strstr(out, "only until a restart") != NULL);
    CHECK(!approved());
    cant_save = NULL;
}

// `tls roots approve` and `forget` are root's, on any channel: an ordinary user's shell, over SSH
// or on the console's channel, is refused with what would work, is asked nothing, and the saved
// approval is as it was. Root over SSH approves and forgets.
TEST(approve_and_forget_are_roots_on_any_channel) {
    static const shell_io_t io_ssh = {.name = "ssh", .console = false};
    const char *names[] = {"root_a", NULL};
    for (int who = 0; who < 3; who++) {
        memset(config.certs_hash, 0, sizeof(config.certs_hash));
        card_put(names);
        static shell_t u;
        memset(&u, 0, sizeof(u));
        u.io = who == 2 ? &io_console : &io_ssh;
        u.login_uid = who == 0 ? 0 : 1000;
        snprintf(u.login_user, sizeof(u.login_user), "%s", who == 0 ? "root" : "alice");
        nth_bind(&u);
        out[0] = '\0';
        job_failed = false;
        asked = NULL;
        char args[] = "approve";
        certstore_command(&u, args);
        if (who == 0) {
            CHECK(asked != NULL);
            char yes[] = "yes";
            u.ask.fn = NULL;
            asked(&u, yes, NULL);
            CHECK(approved());
            out[0] = '\0';
            char fg[] = "forget";
            certstore_command(&u, fg);
            CHECK(!approved());
            CHECK(strstr(out, "needs root") == NULL);
        } else {
            CHECK(asked == NULL);
            CHECK(!approved());
            CHECK(strstr(out, "tls roots: needs root: log in as root (ssh root@<host>) or use "
                              "the serial console\n") != NULL);
            pin_as_is();
            out[0] = '\0';
            char fg[] = "forget";
            certstore_command(&u, fg);
            CHECK(approved());                          // still pinned: nothing forgotten
            CHECK(strstr(out, "needs root") != NULL);
            CHECK(strstr(out, "forgotten") == NULL);
        }
    }
    asked = NULL;
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    nth_clear();
    nth_bind(&sh);
    nth_bind(&sh2);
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
    int loaded = 0;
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
    int loaded = 0;
    CHECK(verify_with_card(&evil_n, &loaded) != WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 1);
    CHECK(strstr(logged, "1 certificate(s) in " CERTSTORE_FILE " skipped (no. 2: not a CA certificate)") != NULL);
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);  // root A still works

    // Logged once, not per connection.
    logged[0] = '\0';
    CHECK(verify_with_card(&evil_n, &loaded) != WOLFSSL_SUCCESS);
    CHECK(strstr(logged, "skipped") == NULL);
}

// #1831: an approved file whose roots aren't in use says why, for the message of a connection that
// fails for want of a root; one that is used, or none approved, says nothing.
TEST(load_says_why_the_list_is_unused) {
    const char *names[] = {"root_a", "dev_n", NULL}, *none[] = {"dev_n", NULL};
    int loaded;
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    card_put(names);
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK(unused == NULL);                              // not approved
    pin_as_is();
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK(unused == NULL);                              // used, one certificate skipped
    card_put(none);
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK(unused && !strcmp(unused, "changed since approval"));
    pin_as_is();
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK(unused && !strcmp(unused, "no certificate in it can be used"));
    CHECK(unused && strlen(unused) <= CERTSTORE_UNUSED_MAX);
    card_write(0);
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK(unused && !strcmp(unused, "empty"));
    card_remove();
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK(unused && !strcmp(unused, "no such file"));
    CHECK_EQ(loaded, 0);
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
    int loaded = 0;
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 1);
    CHECK(strstr(logged, "1 certificate(s) in " CERTSTORE_FILE " skipped (no. 2: expired)") !=
          NULL);
    CHECK(undated);                             // told to the connection
    // One that isn't a CA is no question of the clock, whichever comes last.
    const char *others[][4] = {{"root_a", NULL}, {"root_a", "dev_n", NULL}, {"root_a", "expired_a", "dev_n", NULL}};
    for (int i = 0; i < 3; i++) {
        card_put(others[i]);
        pin_as_is();
        CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
        CHECK_EQ(undated, i == 2);
    }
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
    CHECK_EQ(fs_set_times(&FS_ROOT, CERTSTORE_FILE, fs_time_s(mtime)), FS_OK);
    certstore_info(&again);
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 2);
    CHECK_EQ(fs_set_times(&FS_ROOT, CERTSTORE_FILE, (fs_time_t){ .sec = mtime, .nsec = 1000 }), FS_OK);
    certstore_info(&again);                              // and within the same second
    certstore_info(&again);
    CHECK_EQ(card_opens(), before + 3);
    before++;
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
    CHECK(!again.used && again.why && !strcmp(again.why, "SHA-256 differs; re-approve it as root"));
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
        CHECK_EQ(certstore_setup_cost(), SRAM_COST(card_len)); // a stat holds no handle either
}

// A file where the file's directory should be: no file, as a missing one (FS_NOTDIR, #1268). Not
// approved, there are no extra roots, rather than a file that isn't approved; approve says there
// is no file.
TEST(a_file_on_the_way_is_no_file) {
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    card_write(0);
    card_remove();
    CHECK_EQ(fs_remove(&FS_ROOT, CARD_TLS_DIR), FS_OK);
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
    CHECK_EQ(fs_remove(&FS_ROOT, CARD_TLS_DIR), FS_OK);
}

// `tls roots`'s figures from the file itself, not certstore_info()'s cache: as after a card change.
static void info_now(certstore_info_t *info) {
    fs_mem_card_change(true);                           // as after a card change
    certstore_info(info);
}

// The file in one read into a buffer in SRAM: the Pico 2 W's path, and the Plus's when the pool is
// full.
TEST(the_file_is_one_read_in_sram) {
#ifdef SOS_CERTS_PSRAM
    fill_pool_but(0);
#endif
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    pin_as_is();
    reads_reset();
    certstore_info_t info;
    info_now(&info);
    CHECK(info.used && info.count == 2);
    CHECK_EQ(card_reads, 1);
    CHECK_EQ(certs_in_pool, 0);
    CHECK_EQ(certstore_setup_cost(), card_len);         // all of it from SRAM
#ifdef SOS_CERTS_PSRAM
    drain();
#endif
}

#ifdef SOS_CERTS_PSRAM
// --- over a PSRAM pool (test_certstore_psram; psram.md §7 phase 3, #1163) ----------------------
//
// Every case above runs again over a pool, with the file layer taking PSRAM buffers as over ext4
// (fs/fs.h: its card layer sends them through SRAM, ext4.md §5.3). Then: that the
// file's buffer is in the pool, one read, for `approve`, for a connection's roots and for `tls
// roots`; that the connection's admission then counts no SRAM for it; and that a full pool sends
// it to SRAM, counted as a fallback.

TEST(the_file_is_read_into_the_pool) {
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    size_t fb = heap_bulk_fallbacks();
    memset(config.certs_hash, 0, sizeof(config.certs_hash));
    reads_reset();
    approve();
    CHECK(approved());
    CHECK_EQ(card_reads, 1);
    CHECK(certs_in_pool >= card_len);
    reads_reset();
    int loaded = 0;
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 2);
    CHECK(card_reads == 1 && certs_in_pool >= card_len);
    reads_reset();
    certstore_info_t info;
    info_now(&info);
    CHECK(info.used && info.count == 2);
    CHECK(card_reads == 1 && certs_in_pool >= card_len);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(certstore_setup_cost(), 0);                // the pool holds it: no SRAM to admit
}

TEST(a_full_pool_sends_the_file_to_sram) {
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    pin_as_is();
    fill_pool_but(0);
    CHECK_EQ(certstore_setup_cost(), card_len);
    size_t fb = heap_bulk_fallbacks();
    reads_reset();
    int loaded = 0;
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 2);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK_EQ(card_reads, 1);
    CHECK_EQ(certs_in_pool, 0);
    drain();
}

// The pool filled after admission counted none of the file for SRAM: the fallback keeps the
// reserve, so with SRAM short of it the file isn't read and the load takes no card roots (the
// built-in ones alone, as for an unreadable file). Then SRAM with room takes it again.
TEST(a_full_pool_keeps_sram_reserve_for_the_file) {
    const char *names[] = {"root_a", "root_b", NULL};
    card_put(names);
    pin_as_is();
    CHECK_EQ(certstore_setup_cost(), 0);                // admitted while the pool had room
    fill_pool_but(0);
    sram_free = heap_reserve() + card_len - 1;          // the file would cut into the reserve
    size_t fb = heap_bulk_fallbacks();
    reads_reset();
    int loaded = 99;
    CHECK(verify_with_card(&inter_a, &loaded) != WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 0);
    CHECK_EQ(card_reads, 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK_EQ(heap_tag_used(HEAP_CERTS), 0);
    sram_free = heap_reserve() + card_len;              // now it fits beside the reserve
    reads_reset();
    CHECK_EQ(verify_with_card(&inter_a, &loaded), WOLFSSL_SUCCESS);
    CHECK_EQ(loaded, 2);
    CHECK_EQ(card_reads, 1);
    sram_free = SIZE_MAX;
    drain();
}
#endif

int main(void) {
    wolfSSL_Init();
#ifdef SOS_CERTS_PSRAM
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
#endif
    fs_mem_reset();
    fs_init(&fs_mem_backend);    // the layer reaches this card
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
    RUN(out_of_memory_while_the_roots_load);
    RUN(approve_ca_file);
    RUN(a_second_approve_is_refused_while_the_first_is_asking);
    RUN(approve_and_forget_are_roots_on_any_channel);
    RUN(approve_refuses_device_cert);
    RUN(approve_refuses_no_keycertsign);
    RUN(approve_serial_zero_root);
    RUN(load_skips_device_cert_approved_before);
    RUN(load_says_why_the_list_is_unused);
    RUN(approve_names_expired);
    RUN(approve_clock_not_set);
    RUN(load_skips_expired);
    RUN(info_is_cached_until_something_changes);
    RUN(reads_give_their_handles_back);
    RUN(a_file_on_the_way_is_no_file);
    RUN(the_file_is_one_read_in_sram);
#ifdef SOS_CERTS_PSRAM
    RUN(the_file_is_read_into_the_pool);
    RUN(a_full_pool_sends_the_file_to_sram);
    RUN(a_full_pool_keeps_sram_reserve_for_the_file);
#endif
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
