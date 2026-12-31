// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tls roots add`: see certadd.h and docs/design/tls-roots-add.md.
//
// A shell job in three phases, each polled a step at a time:
//   capture: a TLS connection to the host with the roots trusted now, keeping the chain it sends
//            (tls_open_ex()'s chain callback); it must fail for want of a trusted root (§4.1);
//   fetch:   from the highest certificate sent, up through issuer certificates (the AIA caIssuers
//            URL, or <root-url> for the first one), each checked as a link (certcheck_link()),
//            until a self-signed root (§4.2). A root from <root-url> may instead issue a lower
//            certificate the server sent: the self-signed twin of a cross-signed certificate at
//            the top (GTS Root R4 for imap.gmail.com, sent as issued by GlobalSign Root CA);
//   prove:   a second connection with that root added for it alone must verify fully (§4.3).
//   twin:    when the root came from above a cross-signed-looking top certificate, the URL the
//            certificate below it names is fetched once more: a self-signed root there that
//            issues it is shown as the alternative, with the command that adds it instead.
// Then the root is shown and the job ends with a question (§4.4). Only 'yes' writes: the file is
// read and checked against its approval again, the root appended from that buffer, staged in
// /var/conf/tmp and put in place (files/stage.h), and its hash pinned (§4.5).
//
// Nothing here makes anything trusted: the person at the console compares the fingerprint with
// a source of their own before 'yes' (§5.1).

#include "tls/certadd.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "files/files.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "net/http.h"
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/tzshow.h"
#include "tls/certbundle.h"
#include "tls/certchain.h"
#include "tls/certcheck.h"
#include "tls/certstore.h"
#include "tls/tls.h"

#define CMD "tls roots add"
#define CHAIN_MAX_CERTS 6               // certificates kept from what the server sends
#define CHAIN_MAX_BYTES (16 * 1024)     // ... and their bytes together
#define CERT_MAX 4096                   // one fetched certificate (and the walk's current one)
#define FETCHES_MAX 3                   // issuer certificates fetched
#define FETCH_TIMEOUT_MS 10000
#define TLS_TIMEOUT_MS 30000            // DNS, connect and handshake, per connection
#define REDIRECTS_MAX 5
#define HOST_MAX 63                     // as tls.c's TLS_HOST_MAX
#define NTS_KE_PORT 4460                // NTS-KE servers need the ALPN below (RFC 8915)
#define NTS_KE_ALPN "ntske/1"
#define YEAR_S (365LL * 24 * 3600)

typedef enum {
    P_CAPTURE,
    P_FETCH,
    P_PROVE,
    P_TWIN,
} add_phase_t;

typedef struct {
    add_phase_t phase;
    char host[HOST_MAX + 1];
    uint16_t port;
    const char *alpn;               // NULL or NTS_KE_ALPN
    char root_url[CERTCHECK_URL_MAX + 1];  // "" if not given
    tls_conn_t *conn;
    http_req_t *req;

    // The chain as the server sent it: chain[0] is its own certificate.
    uint8_t chain[CHAIN_MAX_BYTES];
    size_t chain_off[CHAIN_MAX_CERTS], chain_len[CHAIN_MAX_CERTS];
    unsigned chain_n;
    bool chain_seen, chain_too_long;

    // The walk: the certificate it's at (a copy), the fetches made, and whether any came over
    // plain http.
    uint8_t cur[CERT_MAX];
    size_t cur_len;
    certcheck_info_t cur_info;
    unsigned fetches;
    bool plain;
    char url[CERTCHECK_URL_MAX + 1];    // the fetch running
    uint8_t body[CERT_MAX + 1];
    size_t body_len;
    uint8_t der[CERT_MAX + 1];          // the fetched certificate, parsed

    // The twin check (after the proof): the URL tried, and a root found there.
    bool twin_found;
    char twin_url[CERTCHECK_URL_MAX + 1];
    char twin_cn[CERTCHECK_NAME_MAX + 1];
    uint8_t twin_sha256[WC_SHA256_DIGEST_SIZE];
} add_job_t;

// The root waiting for 'yes' (one at a time: the last `add`'s). Static, so a question dropped
// without an answer (the session ended, Ctrl-C) is freed by the next `add`. An earlier add's
// question can still be up in a stopped background job: the answer names its question by number,
// not by the block's address, which a later add's block can come back at.
typedef struct {
    uint32_t seq;                       // which question this is
    uint8_t der[CERT_MAX];
    size_t len;
    char cn[CERTCHECK_NAME_MAX + 1];
    char host[HOST_MAX + 1];
} add_pending_t;
static add_pending_t *pending;
static uint32_t pending_seq;            // the last question's number

// One question at a time across the shells (users.md §8.1): a second `add` is refused while
// another's question is open, and one that reaches its question while another is open ends there,
// since asking would void the open one. A question dropped unanswered holds nothing.
static void on_answer(shell_t *sh, char *answer, void *arg);
static const shell_answer_fn asking[] = {on_answer};

static void drop_pending(void) {
    heap_release(HEAP_CERTS, pending);
    pending = NULL;
}

// --- output helpers ------------------------------------------------------------------------------

static void print_hex(shell_t *sh, const uint8_t *b, size_t n, bool colons) {
    for (size_t i = 0; i < n; i++)
        shell_eprintf(sh, colons && i ? ":%02X" : "%02X", b[i]);
}

static void print_date(shell_t *sh, int64_t t) {
    char buf[TZSHOW_LEN];
    tzshow(t, TZSHOW_DATE, buf, sizeof(buf));   // the date only, in the saved zone (#672)
    shell_eprintf(sh, "%s", buf);
}

static const char *cn_or(const char *cn) {
    return cn[0] ? cn : "(no common name)";
}

static int64_t now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec;
}

// --- the job's end -------------------------------------------------------------------------------

static bool finish(add_job_t *j) {
    tls_close(j->conn);
    http_close(j->req);
    heap_release(HEAP_CERTS, j);
    return false;
}

static bool fail(shell_t *sh, add_job_t *j, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool fail(shell_t *sh, add_job_t *j, const char *fmt, ...) {
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    shell_eprintf(sh, CMD ": %s\n", msg);
    shell_eprintf(sh, CMD ": nothing added\n");
    shell_job_failed(sh);
    return finish(j);
}

// --- capture (§4.1) ------------------------------------------------------------------------------

static void on_chain(void *arg, unsigned i, unsigned count, const uint8_t *der, size_t len) {
    add_job_t *j = arg;
    j->chain_seen = true;
    if (count > CHAIN_MAX_CERTS || i >= CHAIN_MAX_CERTS) {
        j->chain_too_long = true;
        return;
    }
    size_t off = i ? j->chain_off[i - 1] + j->chain_len[i - 1] : 0;
    if (i != j->chain_n || len > CHAIN_MAX_BYTES - off) {
        j->chain_too_long = true;
        return;
    }
    memcpy(j->chain + off, der, len);
    j->chain_off[i] = off;
    j->chain_len[i] = len;
    j->chain_n = i + 1;
}

static bool open_conn(shell_t *sh, add_job_t *j, const uint8_t *extra, size_t extra_len) {
    tls_opts_t o = {
        .alpn = j->alpn,
        .extra_root = extra,
        .extra_root_len = extra_len,
        .chain_fn = extra ? NULL : on_chain,
        .chain_arg = j,
    };
    j->conn = tls_open_ex(j->host, j->port, &o, TLS_TIMEOUT_MS, TLS_ROOT);      // (its command is root's)
    if (!j->conn) {
        shell_eprintf(sh, CMD ": out of memory\n");
        shell_job_failed(sh);
        return false;
    }
    return true;
}

static void show_sent(shell_t *sh, add_job_t *j) {
    shell_eprintf(sh, "%s sent %u certificate(s):\n", j->host, j->chain_n);
    for (unsigned i = 0; i < j->chain_n; i++) {
        certcheck_info_t ci;
        const char *why;
        if (certcheck_info(j->chain + j->chain_off[i], j->chain_len[i], &ci, &why))
            shell_eprintf(sh, "  %u. %s, issued by %s\n", i + 1, cn_or(ci.subject_cn),
                          cn_or(ci.issuer_cn));
        else
            shell_eprintf(sh, "  %u. (%s)\n", i + 1, why);
    }
}

// Make the certificate at (der, len) the walk's current one.
static bool set_cur(add_job_t *j, const uint8_t *der, size_t len, const char **why) {
    if (len > sizeof(j->cur)) {
        *why = "a certificate larger than 4 KB";
        return false;
    }
    memcpy(j->cur, der, len);
    j->cur_len = len;
    return certcheck_info(j->cur, j->cur_len, &j->cur_info, why);
}

static bool walk(shell_t *sh, add_job_t *j);

static bool capture_step(shell_t *sh, add_job_t *j) {
    tls_state_t st = tls_poll(j->conn);
    if (st == TLS_RESOLVING || st == TLS_CONNECTING || st == TLS_HANDSHAKE)
        return true;
    if (st != TLS_FAILED) {                     // it verifies with what's trusted now
        const tls_stats_t *ts = tls_stats(j->conn);
        shell_eprintf(sh, CMD ": %s already verifies with the roots this board trusts", j->host);
        if (ts->cert_known && ts->cert_issuer[0]) {
            char issuer[sizeof(ts->cert_issuer)];   // the server's text: printable ASCII only
            size_t k = 0;
            for (; ts->cert_issuer[k] && k < sizeof(issuer) - 1; k++) {
                unsigned char c = (unsigned char)ts->cert_issuer[k];
                issuer[k] = c >= 0x20 && c <= 0x7e ? (char)c : '?';
            }
            issuer[k] = '\0';
            shell_eprintf(sh, " (its certificate is from %s)", issuer);
        }
        shell_eprintf(sh, "\n");
        return finish(j);
    }
    char err[96];
    snprintf(err, sizeof(err), "%s", tls_error(j->conn));
    bool untrusted = tls_stats(j->conn)->untrusted, no_memory = tls_stats(j->conn)->no_memory;
    tls_close(j->conn);
    j->conn = NULL;
    if (j->chain_too_long)
        return fail(sh, j, "%s sent more than %d certificates or %d KB", j->host,
                    CHAIN_MAX_CERTS, CHAIN_MAX_BYTES / 1024);
    if (!j->chain_seen || j->chain_n == 0 || j->chain_n > CHAIN_MAX_CERTS)
        return fail(sh, j, "%s:%u: %s; no certificate received", j->host, j->port, err);
    if (no_memory)
        return fail(sh, j, "%s: %s", j->host, err);
    if (!untrusted)
        return fail(sh, j, "%s: %s; adding a root wouldn't change that", j->host, err);
    unsigned top = j->chain_n - 1;              // checked above: 1..CHAIN_MAX_CERTS certificates
    show_sent(sh, j);
    const char *why;
    if (!set_cur(j, j->chain + j->chain_off[top], j->chain_len[top], &why))
        return fail(sh, j, "the highest certificate sent: %s", why);
    return walk(sh, j);
}

// --- prove (§4.3) and ask (§4.4) -----------------------------------------------------------------

static bool show_and_ask(shell_t *sh, add_job_t *j);
static bool start_twin(add_job_t *j);
static bool start_fetch(shell_t *sh, add_job_t *j, const char *url);

static bool prove_step(shell_t *sh, add_job_t *j) {
    tls_state_t st = tls_poll(j->conn);
    if (st == TLS_RESOLVING || st == TLS_CONNECTING || st == TLS_HANDSHAKE)
        return true;
    if (st == TLS_FAILED)
        return fail(sh, j, "%s doesn't verify with %s: %s", j->host, cn_or(j->cur_info.subject_cn),
                    tls_error(j->conn));
    tls_close(j->conn);
    j->conn = NULL;
    if (start_twin(j))
        return true;
    return show_and_ask(sh, j);
}

// The proven root, and the question.
static bool show_and_ask(shell_t *sh, add_job_t *j) {
    const certcheck_info_t *ci = &j->cur_info;
    shell_eprintf(sh, "\nRoot: %s\n", cn_or(ci->subject_cn));
    shell_eprintf(sh, "  %s", ci->key_type);
    if (ci->key_bits)
        shell_eprintf(sh, " %u", ci->key_bits);
    shell_eprintf(sh, ", CA, self-signed");
    // A date in a form certcheck_date() doesn't read is left out, warning and all: shown as
    // 1970 it read as long expired (#534, audit F141).
    if (ci->not_after) {
        shell_eprintf(sh, ", valid until ");
        print_date(sh, ci->not_after);
    } else {
        shell_eprintf(sh, ", expiry date in a form not shown");
    }
    shell_eprintf(sh, "\n  SHA-256 ");
    print_hex(sh, ci->sha256, sizeof(ci->sha256), true);
    // What the second connection proves: with this root added to the trusted ones,
    // <host> verified, its chain linked to it above (#534, audit F127).
    shell_eprintf(sh, "\n  a second connection to %s verified with it added to the trusted roots\n",
                  j->host);
    if (ci->not_after && ci->not_after - now_s() < YEAR_S)
        shell_eprintf(sh, "  warning: it expires within a year\n");
    if (j->plain)
        shell_eprintf(sh, "  note: fetched over plain http; the signature checks above are what "
                          "make that safe\n");
    // The whole fingerprint to look up: a short prefix is a brute force away for whoever can
    // serve the board a fake chain, and they choose the name too (audit F126, #489).
    shell_eprintf(sh, "Compare the fingerprint with a source you trust, for example on your "
                      "computer:\n  tools/root-lookup.sh ");
    print_hex(sh, ci->sha256, sizeof(ci->sha256), false);
    shell_eprintf(sh, "\n");
    if (j->twin_found) {
        certcheck_info_t ti;
        const char *why;
        unsigned top = j->chain_n - 1;
        const char *top_cn = certcheck_info(j->chain + j->chain_off[top], j->chain_len[top], &ti,
                                            &why) ? cn_or(ti.subject_cn) : "?";
        shell_eprintf(sh, "Also: %s, the highest certificate %s sent, is a root of its own (SHA-256 ",
                      top_cn, j->host);
        print_hex(sh, j->twin_sha256, 4, false);
        shell_eprintf(sh, "...), sent as issued by %s. To trust %s instead, answer no and run\n"
                          "  " CMD " %s", cn_or(ci->subject_cn), j->twin_cn, j->host);
        if (j->port != 443)
            shell_eprintf(sh, ":%u", j->port);
        shell_eprintf(sh, " %s\n", j->twin_url);
    }

    if (shell_question_taken(sh, CMD, SHELL_QUESTIONS(asking))) {
        shell_eprintf(sh, CMD ": nothing added\n");
        return finish(j);
    }
    drop_pending();
    // Bulk (docs/design/psram.md §5): a public certificate and its names, copied in here and out
    // into the new file's buffer (add_root()), on core 0's main loop; never itself handed to a
    // file call (§3.2). A fallback takes SRAM as the plain allocation before did
    // (heap_alloc_bulk_unreserved(): no reserve kept, no pressure raised).
    pending = heap_alloc_bulk_unreserved(HEAP_CERTS, sizeof(*pending));
    if (!pending)
        return fail(sh, j, "out of memory");
    memcpy(pending->der, j->cur, j->cur_len);
    pending->seq = ++pending_seq;
    pending->len = j->cur_len;
    memcpy(pending->cn, ci->subject_cn, sizeof(pending->cn));
    memcpy(pending->host, j->host, sizeof(pending->host));
    // What was typed while the job ran must not answer: the fingerprint hasn't been read yet.
    if (!shell_in_background(sh))         // a background job's input is the foreground's (jobs.md)
        shell_ahead_drop(sh);
    shell_ask(sh, "Add it to " CERTSTORE_FILE " and trust the file? Type 'yes': ", false,
              on_answer, (void *)(uintptr_t)pending->seq);
    return finish(j);
}

static bool start_prove(shell_t *sh, add_job_t *j) {
    shell_eprintf(sh, "checking that %s verifies with %s\n", j->host, cn_or(j->cur_info.subject_cn));
    if (!open_conn(sh, j, j->cur, j->cur_len))
        return finish(j);
    j->phase = P_PROVE;
    return true;
}

// --- fetch (§4.2) --------------------------------------------------------------------------------

// The walk is at j->cur: a self-signed root ends it; otherwise fetch its issuer.
static bool walk(shell_t *sh, add_job_t *j) {
    const certcheck_info_t *ci = &j->cur_info;
    if (ci->self_signed) {
        // A root the server sent itself gets no trust for it: it must issue what's below it.
        if (j->fetches == 0 && j->chain_n > 1) {
            const char *why;
            unsigned below = j->chain_n - 2;
            if (!certcheck_link(j->cur, j->cur_len, j->chain + j->chain_off[below],
                                j->chain_len[below], &why))
                return fail(sh, j, "the root %s sent doesn't issue the certificate below it: %s",
                            j->host, why);
        }
        return start_prove(sh, j);
    }
    if (j->fetches == FETCHES_MAX)
        return fail(sh, j, "no self-signed root after %d downloads", FETCHES_MAX);
    const char *url = j->fetches == 0 && j->root_url[0] ? j->root_url : ci->aia_url;
    if (!url[0])
        return fail(sh, j, "%s is issued by %s but names no URL to fetch it from%s: find that "
                    "root and run '" CMD " %s <url>'", cn_or(ci->subject_cn), cn_or(ci->issuer_cn),
                    ci->aia_skipped ? " that can be used" : "", j->host);
    // A <root-url> holds whatever the person found: the issuer of the highest certificate, or a
    // root that issues a lower one (§4.2.1). Name only the URL; the "got" line says what came.
    if (url == j->root_url)
        shell_eprintf(sh, "fetching the certificate at %s\n", url);
    else
        shell_eprintf(sh, "fetching %s from %s\n", cn_or(ci->issuer_cn), url);
    if (!start_fetch(sh, j, url))
        return false;
    j->phase = P_FETCH;
    return true;
}

// Start downloading one certificate from url into j->body (http, https, redirects). False and
// *err if it can't start.
static bool begin_get(add_job_t *j, const char *url, const char **err) {
    snprintf(j->url, sizeof(j->url), "%s", url);
    http_opts_t o = {
        .method = "GET",
        .url = j->url,
        .timeout_ms = FETCH_TIMEOUT_MS,
        .max_redirects = REDIRECTS_MAX,
        .allow_plain = true,
        .root = true,
    };
    j->req = http_start(&o, err);
    j->body_len = 0;
    return j->req != NULL;
}

// The same for the walk: false after fail() if it can't start.
static bool start_fetch(shell_t *sh, add_job_t *j, const char *url) {
    const char *err;
    if (!begin_get(j, url, &err))
        return fail(sh, j, "%s: %s", j->url, err);
    return true;
}

// The highest certificate sent issued, as the server sent it, by the root just proven: it may be
// a cross-signed copy of a root of its own (§4.2.1). The certificate below it names, in its AIA
// URL, where its issuer is published; fetch that once to look for a self-signed twin. Only when
// the root was fetched from above the chain, the top is a CA that isn't self-signed, and that URL
// isn't one already used. True if the fetch started (P_TWIN); never fails the job.
static bool start_twin(add_job_t *j) {
    if (j->fetches == 0 || j->chain_n < 2)
        return false;
    unsigned top = j->chain_n - 1;
    certcheck_info_t ti, bi;
    const char *why;
    if (!certcheck_info(j->chain + j->chain_off[top], j->chain_len[top], &ti, &why) ||
        !ti.ca || ti.self_signed ||
        !certcheck_info(j->chain + j->chain_off[top - 1], j->chain_len[top - 1], &bi, &why) ||
        !bi.aia_url[0] || !strcmp(bi.aia_url, ti.aia_url) || !strcmp(bi.aia_url, j->root_url))
        return false;
    const char *err;
    if (!begin_get(j, bi.aia_url, &err))
        return false;
    j->phase = P_TWIN;
    return true;
}

// The twin's body is in (or the fetch ended): note a self-signed root that issues the
// certificate below the top, then go on to the question either way.
static bool twin_done(shell_t *sh, add_job_t *j, bool ok) {
    if (ok) {
        certbundle_cert_t certs[2];
        const char *why = NULL;
        size_t n = certbundle_parse(j->body, j->body_len, j->der, sizeof(j->der), certs, 2, &why);
        certcheck_info_t fi;
        unsigned below = j->chain_n - 2;
        if (n == 1 && certcheck_info(j->der + certs[0].off, certs[0].len, &fi, &why) &&
            fi.self_signed && memcmp(fi.sha256, j->cur_info.sha256, sizeof(fi.sha256)) != 0 &&
            certcheck_link(j->der + certs[0].off, certs[0].len, j->chain + j->chain_off[below],
                           j->chain_len[below], &why)) {
            j->twin_found = true;
            snprintf(j->twin_url, sizeof(j->twin_url), "%s", j->url);
            memcpy(j->twin_cn, fi.subject_cn, sizeof(j->twin_cn));
            memcpy(j->twin_sha256, fi.sha256, sizeof(j->twin_sha256));
        }
    }
    http_close(j->req);
    j->req = NULL;
    return show_and_ask(sh, j);
}

static bool twin_step(shell_t *sh, add_job_t *j) {
    http_state_t s = http_poll(j->req);
    if (s == HTTP_FAILED)
        return twin_done(sh, j, false);
    if (s < HTTP_BODY)
        return true;
    if (http_response(j->req)->status / 100 != 2)
        return twin_done(sh, j, false);
    for (;;) {
        int n = http_read(j->req, j->body + j->body_len, sizeof(j->body) - j->body_len);
        if (n < 0)
            return twin_done(sh, j, http_poll(j->req) == HTTP_DONE);
        if (n == 0)
            return true;
        j->body_len += (size_t)n;
        if (j->body_len > CERT_MAX)
            return twin_done(sh, j, false);
    }
}

// Which certificate the server sent below the top does `root` issue? Its index, or -1.
static int issues_lower(const add_job_t *j, const uint8_t *root, size_t root_len) {
    for (int k = (int)j->chain_n - 2; k >= 0; k--) {
        const char *why;
        if (certcheck_link(root, root_len, j->chain + j->chain_off[k], j->chain_len[k], &why))
            return k;
    }
    return -1;
}

// The body is in: one certificate, DER or PEM, that issues j->cur.
static bool fetched(shell_t *sh, add_job_t *j) {
    j->plain |= http_plain(j->req);
    http_close(j->req);
    j->req = NULL;
    certbundle_cert_t certs[2];
    const char *why = NULL;
    size_t n = certbundle_parse(j->body, j->body_len, j->der, sizeof(j->der), certs, 2, &why);
    if (n != 1)
        return fail(sh, j, "%s: not one certificate (%s)", j->url,
                    n ? "more than one" : why ? why : "?");
    certcheck_info_t fi;
    if (!certcheck_info(j->der + certs[0].off, certs[0].len, &fi, &why))
        return fail(sh, j, "%s: %s (a PKCS#7 bundle isn't supported)", j->url, why);
    if (!certcheck_link(j->der + certs[0].off, certs[0].len, j->cur, j->cur_len, &why)) {
        // <root-url> may name a root that issues a lower certificate the server sent: the
        // self-signed twin of a cross-signed certificate at the top (§4.2.1). The certificates
        // above the one it issues are left out; the second connection proves the result.
        int k = j->fetches == 0 && j->root_url[0] && fi.self_signed
                    ? issues_lower(j, j->der + certs[0].off, certs[0].len) : -1;
        if (k < 0)
            return fail(sh, j, "%s: %s doesn't issue %s: %s", j->url, cn_or(fi.subject_cn),
                        cn_or(j->cur_info.subject_cn), why);
        certcheck_info_t ki;
        const char *kwhy;
        const char *kcn = certcheck_info(j->chain + j->chain_off[k], j->chain_len[k], &ki, &kwhy)
                              ? cn_or(ki.subject_cn) : "?";
        j->fetches++;
        if (!set_cur(j, j->der + certs[0].off, certs[0].len, &why))
            return fail(sh, j, "%s: %s", j->url, why);
        shell_eprintf(sh, "  got %s, a root: it issues %s (certificate %d sent); the certificate(s) "
                          "above that are left out\n", cn_or(j->cur_info.subject_cn), kcn, k + 1);
        return walk(sh, j);
    }
    j->fetches++;
    if (!set_cur(j, j->der + certs[0].off, certs[0].len, &why))
        return fail(sh, j, "%s: %s", j->url, why);
    shell_eprintf(sh, "  got %s, issued by %s\n", cn_or(j->cur_info.subject_cn),
                  cn_or(j->cur_info.issuer_cn));
    return walk(sh, j);
}

static bool fetch_step(shell_t *sh, add_job_t *j) {
    http_state_t s = http_poll(j->req);
    if (s == HTTP_FAILED)
        return fail(sh, j, "%s: %s", j->url, http_error(j->req));
    if (s < HTTP_BODY)
        return true;
    const http_resp_t *p = http_response(j->req);
    if (p->status / 100 != 2)
        return fail(sh, j, "%s: HTTP status %d", j->url, p->status);
    for (;;) {
        int n = http_read(j->req, j->body + j->body_len, sizeof(j->body) - j->body_len);
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE)
                return fail(sh, j, "%s: %s", j->url, http_error(j->req));
            return fetched(sh, j);
        }
        if (n == 0)
            return true;
        j->body_len += (size_t)n;
        if (j->body_len > CERT_MAX)
            return fail(sh, j, "%s: larger than %d KB, not one certificate", j->url,
                        CERT_MAX / 1024);
    }
}

static bool add_step(shell_t *sh, void *arg, bool cancel) {
    add_job_t *j = arg;
    if (cancel) {
        shell_eprintf(sh, CMD ": stopped; nothing added\n");
        return finish(j);
    }
    switch (j->phase) {
    case P_CAPTURE:
        return capture_step(sh, j);
    case P_FETCH:
        return fetch_step(sh, j);
    case P_PROVE:
        return prove_step(sh, j);
    case P_TWIN:
        return twin_step(sh, j);
    }
    return finish(j);
}

// --- write and approve (§4.5) --------------------------------------------------------------------

// A block a file call reaches: the stage, with its handle, and the new file's text, which
// fs_write() reads. Bulk (docs/design/psram.md §5): the file layer takes PSRAM buffers (fs/fs.h,
// FS_HEAP_FILES). Unlike FS_HEAP_FILES's blocks, which keep the reserve when they fall back to
// SRAM, these keep none, as the job doesn't (heap_alloc_bulk_unreserved()): they took none before
// they moved, and `tls roots add` is not admitted.
static void *file_alloc(size_t n) {
    return heap_alloc_bulk_unreserved(HEAP_CERTS, n);
}

// The new file, staged and put in place by one rename: a power cut leaves the old file or the new
// one (files/stage.h). The stage is on the heap. FS_OK, or why not: the file is then as it was, or,
// with *placed, it may be the new one.
//
// On the card when it returns, not within the group's age (ext4.md §16): its hash goes to the
// flash next, which has it at once. (A heap too short for a commit leaves it for the group's.)
static fs_err_t write_file(const fs_cred_t *who, const uint8_t *data, size_t len, bool *placed) {
    *placed = false;
    stage_t *st = file_alloc(sizeof(*st));      // its handle
    if (!st)
        return FS_NOMEM;
    fs_err_t err = stage_open(st, who, CERTSTORE_FILE);
    if (err == FS_OK) {
        size_t bw = 0;
        err = fs_write(&st->f, data, len, &bw);
        if (err == FS_OK && bw != len)
            err = FS_NOSPC;                     // card full
        if (err == FS_OK)
            err = stage_commit(st);
        else
            stage_abort(st);
    }
    if (err == FS_OK) {
        *placed = true;
        err = fs_sync_all();
        if (err == FS_NOMEM)                    // again: a commit that ran out partway left the
            err = fs_sync_all();                // card read-only, and this says so
        if (err == FS_NOMEM)
            err = FS_OK;
    }
    heap_release(HEAP_CERTS, st);
    return err;
}

static void add_root(shell_t *sh, const add_pending_t *p) {
    uint8_t *old = NULL, *out = NULL;
    size_t old_len = 0;
    const char *why = NULL;
    bool added = false;
    certstore_base_t base = certstore_add_base(&old, &old_len, &why);
    if (base == CERTSTORE_BASE_REFUSED) {
        shell_eprintf(sh, CMD ": %s: %s\n", CERTSTORE_FILE, why ? why : "can't be used");
        goto out;
    }
    char text[CERTCHAIN_COMMENT_MAX + 1], date[24];
    timeconv_format(now_s(), date, sizeof(date));   // kept in the file: UTC, as everything stored
    date[10] = '\0';
    // Cut to fit, on purpose; the length is looked at so GCC -O2 knows the cut is meant.
    if (snprintf(text, sizeof(text), "%s, added for %s on %s", cn_or(p->cn), p->host, date) < 0)
        text[0] = '\0';
    // A DER file is written again as PEM, about 1.37 times its size (#534, audit F136).
    size_t cap = certchain_append_cap(old, old_len, p->len);
    out = file_alloc(cap);                      // fs_write()'s buffer
    if (!out) {
        shell_eprintf(sh, CMD ": out of memory\n");
        goto out;
    }
    size_t n = certchain_append(old, old_len, p->der, p->len, text, out, cap, &why);
    if (!n) {
        shell_eprintf(sh, CMD ": %s: %s\n", CERTSTORE_FILE, why);
        goto out;
    }
    // The console's (certadd_start() refused any other shell): its cred lets it make /var/conf.
    fs_err_t err = files_make_dirs(files_cred(sh), CARD_TLS_DIR, true);
    if (err != FS_OK) {
        shell_eprintf(sh, CMD ": " CARD_TLS_DIR ": %s\n", fs_strerror(err));
        goto out;
    }
    bool placed;
    err = write_file(files_cred(sh), out, n, &placed);
    if (err != FS_OK) {
        shell_eprintf(sh, CMD ": %s: %s; nothing approved%s\n", CERTSTORE_FILE,
                      fs_strerror(err), placed ? " (the file may have changed: 'tls roots' shows it)"
                                               : "");
        goto out;
    }
    uint8_t hash[WC_SHA256_DIGEST_SIZE];
    const char *no = wc_Sha256Hash(out, (word32)n, hash)        // exactly the bytes written
                         ? "out of memory" : certstore_pin(hash);
    if (no) {
        shell_eprintf(sh, CMD ": %s has it now, but isn't approved: %s\n"
                      "'tls roots approve' tries again\n", CERTSTORE_FILE, no);
        goto out;
    }
    shell_log_change(sh, "config: %s: added %s for %s", CERTSTORE_FILE,
                     cn_or(p->cn), p->host);
    shell_eprintf(sh, "added: TLS uses it from the next connection\n");
    added = true;
out:
    if (!added)
        shell_job_failed(sh);
    heap_release(HEAP_CERTS, out);
    heap_release(HEAP_CERTS, old);
}

static void on_answer(shell_t *sh, char *answer, void *arg) {
    if (!pending || (uintptr_t)arg != pending->seq) {
        if (answer) {                           // an earlier add's question: its root is gone
            shell_eprintf(sh, "not added: a later '" CMD "' replaced this question\n");
            shell_job_failed(sh);
        }
        return;
    }
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "not added\n");
        shell_job_failed(sh);
    } else {
        add_root(sh, pending);
    }
    drop_pending();
}

// --- the command ---------------------------------------------------------------------------------

static void usage(shell_t *sh) {
    shell_eprintf(sh, "usage: tls roots add <host>[:port] [<root-url>]\n");
    shell_job_misused(sh);
}

// "<host>[:port]": a DNS name and a port (443 if none). An IP address parses, and is then
// refused with TLS_IP_HOST (#490).
static bool parse_target(const char *s, add_job_t *j) {
    const char *colon = strchr(s, ':');
    size_t n = colon ? (size_t)(colon - s) : strlen(s);
    if (!n || n > HOST_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.'))
            return false;
    }
    memcpy(j->host, s, n);
    j->host[n] = '\0';
    j->port = 443;
    if (colon) {
        char *end;
        long port = strtol(colon + 1, &end, 10);
        if (!colon[1] || *end || port < 1 || port > 65535)
            return false;
        j->port = (uint16_t)port;
    }
    j->alpn = j->port == NTS_KE_PORT ? NTS_KE_ALPN : NULL;
    return true;
}

// The command up to its job: false, after saying why, when it doesn't start.
static bool certadd_start(shell_t *sh, char *args) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "tls roots add");
        return false;                   // certadd_command() fails it: `&&` doesn't go on (#542)
    }
    char *argv[3] = {NULL};
    int argc = 0;
    for (char *t = strtok(args, " "); t; t = strtok(NULL, " ")) {
        if (argc == 2) {
            usage(sh);
            return false;
        }
        argv[argc++] = t;
    }
    if (argc < 1) {
        usage(sh);
        return false;
    }
    // The checks compare dates: without the time, an expired certificate would pass (§4.3).
    if (!timesync_clock_set()) {
        shell_eprintf(sh, CMD ": the clock isn't set: run 'timectl sync' first\n");
        return false;
    }
    // The same check as before writing (add_root(), which makes it again): said now, it saves
    // the connections and the question when the answer could only be a refusal.
    uint8_t *base_buf;
    size_t base_len;
    const char *base_why;
    certstore_base_t base = certstore_add_base(&base_buf, &base_len, &base_why);
    heap_release(HEAP_CERTS, base_buf);
    if (base == CERTSTORE_BASE_REFUSED) {
        shell_eprintf(sh, CMD ": %s: %s\n", CERTSTORE_FILE, base_why ? base_why : "can't be used");
        return false;
    }
    if (shell_question_taken(sh, CMD, SHELL_QUESTIONS(asking)))
        return false;
    drop_pending();                             // a question left unanswered by an earlier run
    // Bulk (docs/design/psram.md §5): the chain the server sent and the certificates fetched, all
    // public, and the job's names. Filled on core 0's main loop only: the chain by on_chain() from
    // tls.c's verify callback, inside wolfSSL_connect() under tls_poll(); the body by http_read(),
    // which copies out of the request's own buffer; never from lwIP's callbacks (§3.4). No member
    // is a file's buffer or is handed to lwIP (§3.2): tls_open_ex() copies the host name and the
    // extra root. A fallback takes SRAM as the plain allocation before did
    // (heap_alloc_bulk_unreserved(): no reserve kept, no pressure raised).
    add_job_t *j = heap_zalloc_bulk_unreserved(HEAP_CERTS, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, CMD ": out of memory\n");
        return false;
    }
    if (!parse_target(argv[0], j)) {
        shell_eprintf(sh, CMD ": %s: not a host name, with an optional :port\n", argv[0]);
        heap_release(HEAP_CERTS, j);
        return false;
    }
    if (tls_host_is_ip(j->host)) {
        shell_eprintf(sh, CMD ": %s: " TLS_IP_HOST "; use its name\n", j->host);
        heap_release(HEAP_CERTS, j);
        return false;
    }
    if (argv[1]) {
        http_url_t u;
        const char *err = http_url_parse_any(argv[1], &u, true);
        if (err || strlen(argv[1]) > CERTCHECK_URL_MAX) {
            shell_eprintf(sh, CMD ": %s: %s\n", argv[1], err ? err : "URL too long");
            heap_release(HEAP_CERTS, j);
            return false;
        }
        snprintf(j->root_url, sizeof(j->root_url), "%s", argv[1]);
    }
    shell_eprintf(sh, "connecting to %s:%u\n", j->host, j->port);
    if (!open_conn(sh, j, NULL, 0)) {
        heap_release(HEAP_CERTS, j);
        return false;
    }
    j->phase = P_CAPTURE;
    shell_run_job(sh, add_step, j);
    return true;
}

// Every refusal before the job fails the command (#554): a scripted console session, or a line
// with a pipe, can tell it from a success.
void certadd_command(shell_t *sh, char *args) {
    if (!certadd_start(sh, args))
        shell_job_failed(sh);
}
