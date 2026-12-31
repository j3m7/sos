// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/certstore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/config.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/settings.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "time/timesync.h"
#include "time/tzshow.h"
#include "tls/certadd.h"
#include "tls/certbundle.h"
#include "tls/certcheck.h"
#include "tls/certread.h"
#include "tls/tls.h"
#include "tls/trust.h"

typedef enum {
    ST_NOT_APPROVED,    // no hash pinned
    ST_OK,              // file matches the approved hash
    ST_CHANGED,         // file differs from what was approved
    ST_MISSING,         // no card, or no file
    ST_UNREADABLE,      // read error, empty or too big
} certs_state_t;

static const char *const state_text[] = {
    "none approved", "approved", "changed since approval: not used",
    "missing: not used", "unreadable: not used",
};

static bool pinned(void) {
    const uint8_t *h = settings()->certs_hash;
    for (unsigned i = 0; i < CONFIG_CERTS_HASH_LEN; i++)
        if (h[i])
            return true;
    return false;
}

// Every read here is SOS's own, of a fixed path whose contents it checks against the hash pinned
// in flash, whoever's connection or command asked: the firmware's cred (FS_SYSTEM), so that what
// TLS trusts never depends on who opened the connection once the layer checks reads too.
#define READER (&FS_SYSTEM)

// Read the whole file into a new buffer. ST_OK on success (*buf to free).
static certs_state_t read_file(uint8_t **buf, size_t *len, const char **why) {
    *buf = NULL;
    *len = 0;
    if (!sdcard_mount(NULL)) {
        *why = "no SD card";
        return ST_MISSING;
    }
    fs_file_t f;                                // where the FIL was: this frame's own
    fs_err_t err = fs_open(&f, READER, CERTSTORE_FILE, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_ISDIR) {
        *why = "no such file";
        return ST_MISSING;
    }
    if (err != FS_OK) {
        *why = "can't open it (in use?)";
        return ST_UNREADABLE;
    }
    uint64_t size = fs_size(&f);
    if (size == 0 || size > CERTSTORE_FILE_MAX) {
        fs_close(&f);
        *why = size ? "larger than 64 KB" : "empty";
        return ST_UNREADABLE;
    }
    // Public certificates, hashed, parsed in place and copied from (wolfSSL's load, `tls roots
    // add`'s new file) on core 0's main loop. Bulk (docs/design/psram.md §5): fs_read() may fill
    // PSRAM, since the card layer sends it through SRAM (fs/fs.h, FS_HEAP_FILES). With a pool,
    // a connection's admission counted none of the file when the pool had room for it
    // (certstore_setup_cost()), so a pool that filled since sends it to SRAM only beside the
    // reserve (heap_alloc_in()): refused, this load has no roots. Without one,
    // admission counted all of it, and it is the plain allocation it was before
    // (heap_alloc_bulk_unreserved() is heap_alloc() there).
    uint8_t *b = heap_pool_ready(HEAP_POOL_PSRAM)
                     ? heap_alloc_in(HEAP_CERTS, HEAP_BULK, (size_t)size)
                     : heap_alloc_bulk_unreserved(HEAP_CERTS, (size_t)size);
    size_t got = 0;
    if (!b || fs_read(&f, b, (size_t)size, &got) != FS_OK || got != size) {
        heap_release(HEAP_CERTS, b);
        fs_close(&f);
        *why = b ? "read error" : "out of memory";
        return ST_UNREADABLE;
    }
    fs_close(&f);
    *buf = b;
    *len = (size_t)size;
    return ST_OK;
}

// The approved file's SHA-256 is kept in the settings: the field must hold a whole digest.
_Static_assert(CONFIG_CERTS_HASH_LEN == WC_SHA256_DIGEST_SIZE, "certs_hash holds a SHA-256");

// False: not hashed, for want of memory (wolfCrypt keeps its working words in the heap).
static bool sha256(const uint8_t *data, size_t len, uint8_t out[WC_SHA256_DIGEST_SIZE]) {
    return wc_Sha256Hash(data, (word32)len, out) == 0;
}

// The file's size and modification time, or why not. The fs_stat_t (296 bytes) is this frame's
// alone, not its callers' (certstore_info()'s frame is large already).
static __attribute__((noinline)) fs_err_t stat_file(uint64_t *size, fs_time_t *mtime) {
    fs_stat_t st;
    fs_err_t err = fs_stat(READER, CERTSTORE_FILE, &st);
    *size = err == FS_OK ? st.size : 0;
    *mtime = err == FS_OK ? st.mtime : (fs_time_t){ 0 };
    return err;
}

// Whether the file is there, without reading it (for `tls roots` when none is approved).
static bool present(const char **why) {
    if (!sdcard_mount(NULL)) {
        *why = "no SD card";
        return false;
    }
    uint64_t size;
    fs_time_t mtime;
    fs_err_t err = stat_file(&size, &mtime);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR) {
        *why = "no such file";
        return false;
    }
    return true;
}

size_t certstore_setup_cost(void) {
    if (!pinned() || !sdcard_mount(NULL))
        return 0;
    uint64_t size;
    fs_time_t mtime;
    if (stat_file(&size, &mtime) != FS_OK || size > CERTSTORE_FILE_MAX)
        return 0;
    return heap_bulk_sram((size_t)size);        // 0 when the pool will hold it (read_file())
}

// What to do when there is no file to approve.
#define HOW_TO_ADD "put a PEM bundle of root certificates there first (see 'man tls')\n"

// Read the file and compare it with the approved hash.
static certs_state_t read_checked(uint8_t **buf, size_t *len, const char **why) {
    if (!pinned()) {
        *why = NULL;
        return ST_NOT_APPROVED;
    }
    certs_state_t st = read_file(buf, len, why);
    if (st != ST_OK)
        return st;
    uint8_t h[WC_SHA256_DIGEST_SIZE];
    if (!sha256(*buf, *len, h)) {
        heap_release(HEAP_CERTS, *buf);
        *buf = NULL;
        *why = "out of memory";
        return ST_UNREADABLE;
    }
    if (memcmp(h, settings()->certs_hash, sizeof(h))) {
        heap_release(HEAP_CERTS, *buf);
        *buf = NULL;
        *why = "SHA-256 differs; re-approve it as root";
        return ST_CHANGED;
    }
    return ST_OK;
}

// Log the state when it changes (TLS calls this per connection), and certificates skipped (not
// CAs, expired...), once per change of what's skipped, naming the first and why.
typedef struct {
    unsigned count, first;          // how many were skipped; the first one's number (from 1)
    const char *why;                // the first one's reason (tls_root_error())
} skipped_t;

static void note(certs_state_t st, const char *why, unsigned loaded, const skipped_t *sk) {
    static int last = -1;
    static skipped_t last_sk;
    skipped_t now = sk ? *sk : (skipped_t){0, 0, NULL};
    if (now.count && (now.count != last_sk.count || now.first != last_sk.first ||
                      now.why != last_sk.why))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "tls: %u certificate(s) in %s skipped (no. %u: %s)", now.count, CERTSTORE_FILE,
                now.first, now.why);
    last_sk = now;
    if ((int)st == last)
        return;
    last = (int)st;
    if (st == ST_OK)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                "tls: using %u root certificate(s) from %s", loaded, CERTSTORE_FILE);
    else if (st != ST_NOT_APPROVED)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "tls: %s %s (%s); no server is trusted", CERTSTORE_FILE,
                state_text[st], why ? why : "");
}

// Parse the file into DER certificates, written over it (certs[].off within `file`): the file's
// buffer is the only one, so loading the roots takes the file's size, not three times it (#760).
// Hash the file before: its text is gone after. Returns `file`, or NULL (the caller still frees
// `file`).
static uint8_t *parse(uint8_t *file, size_t len, certbundle_cert_t *certs, size_t *count,
                      const char **why) {
    *count = certbundle_parse_in_place(file, len, certs, CERTBUNDLE_MAX_CERTS, why);
    return *count ? file : NULL;
}

int certstore_load(struct WOLFSSL_CTX *ctx, bool dates_ok, const char **unused, bool *undated) {
    uint8_t *file;
    size_t len;
    const char *why = NULL;
    certs_state_t st = read_checked(&file, &len, &why);
    *unused = NULL;
    if (st != ST_OK) {
        note(st, why, 0, NULL);
        if (st != ST_NOT_APPROVED)
            *unused = st == ST_CHANGED ? "changed since approval" : why;
        return 0;
    }
    static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    size_t count = 0;
    uint8_t *der = parse(file, len, certs, &count, &why);
    unsigned loaded = 0;
    skipped_t sk = {0, 0, NULL};
    for (size_t i = 0; der && i < count; i++) {
        // Skipped, the rest still load: one that isn't a CA (in a file approved before #489),
        // or one that has expired since it was approved (#487).
        int r = tls_load_root_ex(ctx, der + certs[i].off, certs[i].len, dates_ok);
        if (r == WOLFSSL_SUCCESS) {
            loaded++;
        } else if (r == MEMORY_E) {             // the board's state, not the file's: not noted
            heap_release(HEAP_CERTS, file);
            return r;
        } else {
            *undated |= tls_root_undated(r);
            if (!sk.count++) {
                sk.first = (unsigned)i + 1;
                sk.why = tls_root_error(r);
            }
        }
    }
    heap_release(HEAP_CERTS, file);
    if (!der && !why)
        why = "no certificates";
    note(der ? ST_OK : ST_UNREADABLE, why, loaded, &sk);
    if (!loaded)
        *unused = der ? "no certificate in it can be used" : "its certificates can't be read";
    return (int)loaded;
}

// --- shell ---------------------------------------------------------------------------------------

static void print_hex(shell_t *sh, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        shell_printf(sh, "%s%02X", i ? ":" : "", b[i]);
}

// Print one certificate; returns false if wolfSSL can't parse it.
static bool describe(shell_t *sh, unsigned n, const uint8_t *der, size_t len) {
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc)
        return false;
    wc_InitDecodedCert(dc, der, (word32)len, NULL);
    bool ok = certread(dc) == 0;
    shell_printf(sh, "%2u. ", n);
    if (!ok) {
        shell_printf(sh, "(wolfSSL can't parse this certificate)\n");
    } else {
        if (dc->subjectCN && dc->subjectCNLen > 0) {
            // The name is the file's to choose: only printable ASCII reaches the terminal, so
            // it can't redraw what the approval shows.
            char cn[65];
            int cn_len = dc->subjectCNLen < (int)sizeof(cn) - 1 ? dc->subjectCNLen : (int)sizeof(cn) - 1;
            for (int i = 0; i < cn_len; i++) {
                unsigned char c = (unsigned char)dc->subjectCN[i];
                cn[i] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
            }
            cn[cn_len] = '\0';
            shell_printf(sh, "%s", cn);
        }
        else
            shell_printf(sh, "(no common name)");
        shell_printf(sh, ": %s%s", dc->keyOID == RSAk ? "RSA" : dc->keyOID == ECDSAk ? "ECDSA"
                     : "other key type", dc->isCA ? ", CA" : ", NOT A CA");
        int64_t t;
        if (certcheck_date(dc->afterDate, dc->afterDateLen, &t)) {
            char buf[TZSHOW_LEN];
            tzshow(t, TZSHOW_DATE, buf, sizeof(buf));   // date only, in the saved zone (#672)
            struct timeval tv;
            gettimeofday(&tv, NULL);
            bool expired = timesync_clock_set() && t < tv.tv_sec;
            shell_printf(sh, ", %s %s", expired ? "EXPIRED" : "valid until", buf);
        }
        shell_printf(sh, "\n");
    }
    uint8_t fp[WC_SHA256_DIGEST_SIZE];
    if (sha256(der, len, fp)) {
        shell_printf(sh, "    SHA-256 ");
        print_hex(sh, fp, sizeof(fp));
        shell_printf(sh, "\n");
    } else {
        shell_printf(sh, "    (out of memory for its SHA-256)\n");
    }
    wc_FreeDecodedCert(dc);
    heap_release(HEAP_NET, dc);
    return ok;
}

// The hash of the file `tls roots approve` listed, for the 'yes' that approves it.
static uint8_t pending_hash[WC_SHA256_DIGEST_SIZE];

const char *certstore_pin(const uint8_t hash[WC_SHA256_DIGEST_SIZE]) {
    return settings_set_bytes(offsetof(sos_config_t, certs_hash), hash, CONFIG_CERTS_HASH_LEN);
}

static const char *forget_change(sos_config_t *cfg, void *arg) {
    (void)arg;
    memset(cfg->certs_hash, 0, CONFIG_CERTS_HASH_LEN);
    return NULL;
}

certstore_base_t certstore_add_base(uint8_t **buf, size_t *len, const char **why) {
    *buf = NULL;
    *len = 0;
    *why = NULL;
    if (!pinned()) {
        if (present(why)) {
            *why = "it isn't approved: review it with 'tls roots approve', or remove it, first";
            return CERTSTORE_BASE_REFUSED;
        }
        if (!sdcard_mounted()) {
            *why = "no SD card";
            return CERTSTORE_BASE_REFUSED;
        }
        return CERTSTORE_BASE_NONE;
    }
    certs_state_t st = read_checked(buf, len, why);
    if (st == ST_OK)
        return CERTSTORE_BASE_OK;
    if (st == ST_MISSING && sdcard_mounted())
        return CERTSTORE_BASE_NONE;             // approved, then removed: nothing is trusted
    if (st == ST_CHANGED)
        *why = "it has changed since it was approved: review it with 'tls roots approve', or "
               "remove it, first";
    return CERTSTORE_BASE_REFUSED;
}

static void on_approve(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "not approved\n");
        shell_job_failed(sh);
        return;
    }
    if (shell_change_failed(sh, certstore_pin(pending_hash)))
        return;
    shell_log_change(sh, "config: %s approved for TLS", CERTSTORE_FILE);
    shell_eprintf(sh, "approved: TLS uses these roots from the next connection\n");
}

static void cmd_approve(shell_t *sh) {
    // The file's hash waits in pending_hash for the 'yes': one asker (users.md §8.1), or a second
    // `approve` would change what the first one's 'yes' approves.
    static const shell_answer_fn asking[] = {on_approve};
    if (shell_question_taken(sh, "tls roots approve", SHELL_QUESTIONS(asking)))
        return;
    uint8_t *file;
    size_t len;
    const char *why = NULL;
    certs_state_t st = read_file(&file, &len, &why);
    if (st != ST_OK) {
        shell_eprintf(sh, "%s: %s\n", CERTSTORE_FILE, why);
        shell_job_failed(sh);
        if (st == ST_MISSING)
            shell_eprintf(sh, HOW_TO_ADD);
        return;
    }
    static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    size_t count = 0;
    if (!sha256(file, len, pending_hash)) {     // exactly the bytes listed here (before the parse,
        heap_release(HEAP_CERTS, file);
        shell_eprintf(sh, "%s: out of memory\n", CERTSTORE_FILE);
        shell_job_failed(sh);
        return;
    }
    uint8_t *der = parse(file, len, certs, &count, &why);       // which writes over them)
    if (!der) {
        heap_release(HEAP_CERTS, file);
        shell_eprintf(sh, "%s: %s\n", CERTSTORE_FILE, why);
        shell_job_failed(sh);
        return;
    }

    // Check TLS can use each one: load them into a throwaway context.
    static bool wolf_init;
    if (!wolf_init)
        wolf_init = wolfSSL_Init() == WOLFSSL_SUCCESS;
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    unsigned usable = 0, not_ca = 0;
    shell_printf(sh, "%s holds %u certificate(s):\n", CERTSTORE_FILE, (unsigned)count);
    for (size_t i = 0; i < count; i++) {
        describe(sh, (unsigned)i + 1, der + certs[i].off, certs[i].len);
        int r = ctx ? tls_load_root(ctx, der + certs[i].off, certs[i].len) : MEMORY_E;
        if (r == WOLFSSL_SUCCESS)
            usable++;
        else if (r == NOT_CA_ERROR) {
            not_ca++;
            shell_printf(sh, "    (not a CA certificate: it can't be a root)\n");
        } else
            shell_printf(sh, "    (TLS can't use this one: %s)\n", tls_root_error(r));
    }
    if (!timesync_clock_set())
        // Roots load without their dates checked until then (trust.c); one that has expired is
        // skipped once the clock is set, and logged (#487).
        shell_printf(sh, "note: the clock isn't set, so these dates weren't checked\n");
    if (ctx)
        wolfSSL_CTX_free(ctx);
    heap_release(HEAP_CERTS, der);
    if (not_ca) {
        // As a root, a device's own certificate would vouch for any host name, not just its
        // own: wolfSSL doesn't check that a root is a CA (#489). SOS can't pin one server.
        shell_eprintf(sh, "%u certificate(s) are not CAs: not approved. A server's own "
                          "certificate can't be trusted as a root; take it out of the file, or "
                          "add the CA that issued it\n", not_ca);
        shell_job_failed(sh);
        return;
    }
    if (!usable) {
        shell_eprintf(sh, "none of them can be used by TLS: not approved\n");
        shell_job_failed(sh);
        return;
    }
    shell_printf(sh, "File SHA-256: ");
    print_hex(sh, pending_hash, sizeof(pending_hash));
    shell_printf(sh, "\n");
    static char prompt[96];                     // shell_ask() keeps the pointer
    snprintf(prompt, sizeof(prompt), "Trust %s certificate(s) above for TLS? Type 'yes': ",
             usable == count ? "the" : "the usable");
    shell_ask(sh, prompt, false, on_approve, NULL);
}

// certstore_info()'s last answer for an approved file, and what it was computed from: the file's
// size and modification time (one fs_stat()), the pinned hash, the card, and whether the clock was
// set (the roots' dates count once it is). sos.tls.roots() in a loop would otherwise read, hash and
// parse up to 64 KB on core 0 every main-loop pass (#520). TLS connections don't use it: they read
// and check the file each time (certstore_load()). A same-size rewrite that is given the
// same date (SFTP) can go unnoticed here: `tls roots` and sos.tls.roots() may then show a stale
// count until the next change, but what TLS trusts is never taken from this cache.
typedef struct {
    bool valid;
    certstore_info_t info;
    uint64_t size;
    fs_time_t mtime;
    uint8_t hash[CONFIG_CERTS_HASH_LEN];
    uint32_t card;
    bool clock_set;
} info_cache_t;
static info_cache_t info_cache;

// Fill `key` (the cache's fields but info) for the file as it is now. False: nothing to key on
// (no approval, no card, no file): the slow path is cheap then.
static bool info_key(info_cache_t *key) {
    if (!pinned() || !sdcard_mounted())
        return false;
    if (stat_file(&key->size, &key->mtime) != FS_OK)
        return false;
    memcpy(key->hash, settings()->certs_hash, sizeof(key->hash));
    key->card = fs_card_id();
    key->clock_set = timesync_clock_set();
    return true;
}

static bool same_key(const info_cache_t *a, const info_cache_t *b) {
    return a->size == b->size && fs_time_same(a->mtime, b->mtime) &&
           !memcmp(a->hash, b->hash, sizeof(a->hash)) && a->card == b->card &&
           a->clock_set == b->clock_set;
}

static void info_uncached(certstore_info_t *info);

void certstore_info(certstore_info_t *info) {
    info_cache_t key = {0};
    bool keyed = info_key(&key);
    if (keyed && info_cache.valid && same_key(&key, &info_cache)) {
        *info = info_cache.info;
        return;
    }
    info_cache.valid = false;
    info_uncached(info);
    // Keep an answer that comes from the file itself: approved and counted, or changed since
    // the approval. Not a passing failure (out of memory, can't open it).
    if (keyed && (info->used ? info->why == NULL : !strcmp(info->state, state_text[ST_CHANGED]))) {
        key.info = *info;
        key.valid = true;
        info_cache = key;
    }
}

static void info_uncached(certstore_info_t *info) {
    uint8_t *file;
    size_t len;
    const char *why = NULL;
    certs_state_t st = read_checked(&file, &len, &why);
    *info = (certstore_info_t){.state = state_text[st], .used = st == ST_OK, .why = why,
                               .not_approved = st == ST_NOT_APPROVED};
    if (st == ST_NOT_APPROVED)
        info->missing = !present(&info->why);
    if (st == ST_OK) {
        static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
        size_t count = 0;
        uint8_t *der = parse(file, len, certs, &count, &why);
        heap_release(HEAP_CERTS, file);
        info->count = (unsigned)count;
        if (!der)
            info->why = why;
    }
}

static void cmd_status(shell_t *sh) {
    certstore_info_t info;
    certstore_info(&info);
    shell_printf(sh, "roots:    %s %s", CERTSTORE_FILE, info.state);
    if (info.used)
        shell_printf(sh, ", %u certificate(s)\n", info.count);
    else
        shell_printf(sh, info.why ? " (%s)\n" : "\n", info.why);
    if (info.not_approved && info.missing)
        shell_printf(sh, "          nothing to approve: " HOW_TO_ADD);
    else if (info.not_approved)
        shell_printf(sh, "          'tls roots approve' as root trusts the file\n");
    else {
        shell_printf(sh, "pinned:   ");
        print_hex(sh, settings()->certs_hash, 8);
        shell_printf(sh, "...\n");
    }
}

void certstore_command(shell_t *sh, char *args) {
    if (!args || !*args) {
        cmd_status(sh);
        return;
    }
    if (!strncmp(args, "add", 3) && (args[3] == ' ' || !args[3])) {
        certadd_command(sh, args + 3);
        return;
    }
    bool approve = !strcmp(args, "approve"), forget = !strcmp(args, "forget");
    if (!approve && !forget) {
        shell_eprintf(sh, "usage: tls roots [approve | forget | add <host>[:port] [<root-url>]]\n");
        shell_job_misused(sh);
        return;
    }
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "tls roots");
        return;
    }
    if (approve) {
        cmd_approve(sh);
        return;
    }
    bool held;
    const char *no = settings_take_away(forget_change, NULL, &held);
    if (!shell_taken_away(sh, no, held))
        return;
    shell_log_change(sh, "config: %s no longer trusted", CERTSTORE_FILE);
    shell_eprintf(sh, "forgotten: TLS trusts no server until roots are approved or added\n");
}
