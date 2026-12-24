// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/tls/certadd.c (`tls roots add`, docs/design/tls-roots-add.md) with the
// firmware's wolfSSL (tests/wolfssh_host) checking the fixtures in tests/data/certs: the server,
// the downloads and the card are fakes. A run sends leaf A and intermediate A, fetches root A from
// intermediate A's AIA URL, proves it, looks for a twin (a 404), asks, and on 'yes' writes the new
// file. Built twice: as on a Pico 2 W (no PSRAM pool) and, as test_certadd_psram, over a pool
// (core/psheap.c over a buffer, docs/design/psram.md §7 phase 3, #1163), where the job, the
// question's certificate and the old file's DER are HEAP_BULK's and the file written stays SRAM's.

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

#include "core/heaptag.h"
#ifdef SOS_CERTS_PSRAM
#include "core/psheap.h"
#endif
#include "files/files.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "net/http.h"
#include "shell/shell.h"
#include "time/timesync.h"
#include "tls/certadd.h"
#include "tls/certbundle.h"
#include "tls/certstore.h"
#include "tls/tls.h"
#include "test.h"
#include "cert_tags.h"
#include "shell_nth_stub.h"

// The file layer takes PSRAM buffers (fs/fs.h), so the stage and the new file's text are bulk
// too: in the pool, when the board has one and it has room.
#if defined(SOS_CERTS_PSRAM)
#define FILE_IN_POOL true
#else
#define FILE_IN_POOL false
#endif

// --- fixtures ----------------------------------------------------------------------------------

typedef struct {
    uint8_t der[4096];
    size_t len;
} cert_t;

static size_t read_pem(const char *name, uint8_t *buf, size_t cap) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.pem", CERTS_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "can't open %s\n", path);
        exit(1);
    }
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static cert_t load(const char *name) {
    static uint8_t pem[16384], der[16384];
    size_t n = read_pem(name, pem, sizeof(pem));
    certbundle_cert_t certs[1];
    const char *why = NULL;
    cert_t c = {.len = 0};
    if (certbundle_parse(pem, n, der, sizeof(der), certs, 1, &why) != 1 ||
        certs[0].len > sizeof(c.der)) {
        fprintf(stderr, "%s: %s\n", name, why ? why : "too big");
        exit(1);
    }
    memcpy(c.der, der + certs[0].off, certs[0].len);
    c.len = certs[0].len;
    return c;
}

static cert_t root_a, inter_a, leaf_a, root_b;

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
#endif

// --- what the fakes saw ------------------------------------------------------------------------

static struct {
    unsigned opens;                     // tls_open_ex() calls
    heap_pool_t job_pool;               // where the job was (the chain callback's argument)
    heap_pool_t extra_pool;             // where the proof's extra root was handed from
    size_t certs_in_pool, certs_all;    // HEAP_CERTS at the question: in the pool, in all
    heap_pool_t stage_pool;             // where the stage, with its file handle, was
    bool written_from_pool;             // fs_write() was handed a pool buffer
    bool committed, synced;             // the stage was committed; then the card was synced
    bool pinned_before_sync;            // the hash went to the flash before that
    unsigned gets;                      // http_start() calls
    char urls[2][128];
} seen;

static void seen_reset(void) {
    memset(&seen, 0, sizeof(seen));
}

// --- the server: TLS ---------------------------------------------------------------------------

typedef struct {
    int n;
} fake_conn_t;
static fake_conn_t conn_capture, conn_prove;
static tls_chain_fn chain_fn;
static void *chain_arg;
static tls_stats_t stats = {.untrusted = true};

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms,
                        tls_use_t use) {
    (void)host;
    (void)port;
    (void)timeout_ms;
    (void)use;
    seen.opens++;
    if (o->chain_fn) {
        chain_fn = o->chain_fn;
        chain_arg = o->chain_arg;
        seen.job_pool = heap_pool_of(o->chain_arg);
        return (tls_conn_t *)&conn_capture;
    }
    seen.extra_pool = heap_pool_of(o->extra_root);
    return (tls_conn_t *)&conn_prove;
}

// The capture fails for want of a root after the chain is handed over; the proof verifies.
tls_state_t tls_poll(tls_conn_t *c) {
    if (c == (tls_conn_t *)&conn_capture) {
        chain_fn(chain_arg, 0, 2, leaf_a.der, leaf_a.len);
        chain_fn(chain_arg, 1, 2, inter_a.der, inter_a.len);
        return TLS_FAILED;
    }
    return TLS_READY;
}

void tls_close(tls_conn_t *c) {
    (void)c;
}

const char *tls_error(const tls_conn_t *c) {
    (void)c;
    return "no trusted root";
}

const tls_stats_t *tls_stats(const tls_conn_t *c) {
    (void)c;
    return &stats;
}

// --- the downloads: intermediate A's issuer (root A), then a 404 for the twin ------------------

typedef struct {
    int n;
} fake_req_t;
static fake_req_t req;
static http_resp_t resp;
static bool body_given;

http_req_t *http_start(const http_opts_t *o, const char **err) {
    (void)err;
    if (seen.gets < 2)
        snprintf(seen.urls[seen.gets], sizeof(seen.urls[0]), "%s", o->url);
    seen.gets++;
    body_given = false;
    resp.status = seen.gets == 1 ? 200 : 404;
    return (http_req_t *)&req;
}

http_state_t http_poll(http_req_t *r) {
    (void)r;
    return body_given ? HTTP_DONE : HTTP_BODY;
}

int http_read(http_req_t *r, void *buf, size_t len) {
    (void)r;
    if (body_given || len < root_a.len)
        return -1;
    memcpy(buf, root_a.der, root_a.len);
    body_given = true;
    return (int)root_a.len;
}

void http_close(http_req_t *r) {
    (void)r;
}

const http_resp_t *http_response(const http_req_t *r) {
    (void)r;
    return &resp;
}

const char *http_error(const http_req_t *r) {
    (void)r;
    return "?";
}

bool http_plain(const http_req_t *r) {
    (void)r;
    return true;
}

const char *http_url_parse_any(const char *url, http_url_t *out, bool allow_plain) {
    (void)url;
    (void)out;
    (void)allow_plain;
    return NULL;
}

// --- the card: the approved file (certstore.c's), and the new one ------------------------------

static const char *base_pem;            // the approved file's fixture, or NULL for none
static uint8_t written[65536];
static size_t written_len;
static unsigned pins;

certstore_base_t certstore_add_base(uint8_t **buf, size_t *len, const char **why) {
    *buf = NULL;
    *len = 0;
    *why = NULL;
    if (!base_pem)
        return CERTSTORE_BASE_NONE;
    static uint8_t pem[16384];
    size_t n = read_pem(base_pem, pem, sizeof(pem));
    // As certstore.c's read_file() takes it.
    *buf = heap_alloc_in(HEAP_CERTS, HEAP_BULK, n);
    if (!*buf)
        *buf = heap_alloc(HEAP_CERTS, n);
    memcpy(*buf, pem, n);
    *len = n;
    return CERTSTORE_BASE_OK;
}

void certstore_pin(shell_t *sh, const uint8_t hash[WC_SHA256_DIGEST_SIZE]) {
    (void)sh;
    (void)hash;
    pins++;
    seen.pinned_before_sync |= !seen.synced;
}

static fs_err_t sync_says = FS_OK;
fs_err_t fs_sync_all(void) {
    seen.synced = seen.committed;
    return sync_says;
}

fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    (void)who;
    (void)path;
    (void)self;
    return FS_OK;
}

const fs_cred_t *files_cred(const shell_t *sh) {
    (void)sh;
    static const fs_cred_t console;     // the fake stage and write never look at it
    return &console;
}

const char *fs_strerror(fs_err_t err) {
    (void)err;
    return "error";
}

fs_err_t stage_open(stage_t *s, const fs_cred_t *who, const char *target) {
    (void)who;
    (void)target;
    seen.stage_pool = heap_pool_of(s);
    written_len = 0;
    return FS_OK;
}

fs_err_t stage_commit(stage_t *s) {
    (void)s;
    seen.committed = true;
    return FS_OK;
}

void stage_abort(stage_t *s) {
    (void)s;
}

fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put) {
    (void)f;
    seen.written_from_pool |= heap_pool_of(buf) == HEAP_POOL_PSRAM;
    memcpy(written + written_len, buf, n);
    written_len += n;
    *put = n;
    return FS_OK;
}

// --- firmware neighbours -----------------------------------------------------------------------

bool timesync_clock_set(void) {
    return true;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

// --- the shell: output collected, the job and the question kept --------------------------------

static char out[16384];
static bool job_failed;
static shell_job_fn job;
static void *job_arg;
static shell_answer_fn asked;
static void *asked_arg;

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    size_t n = strlen(out);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
    va_end(ap);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    job_failed = true;
}

static bool on_trial;
bool shell_refused_on_trial(shell_t *sh, const char *what) {
    if (on_trial)
        shell_eprintf(sh, "%s: on trial\n", what);
    return on_trial;
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    (void)sh;
    job = step;
    job_arg = arg;
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)sh;
    (void)prompt;
    (void)secret;
    asked = answer;
    asked_arg = arg;
    seen.certs_in_pool = heap_tag_used_in(HEAP_CERTS, HEAP_POOL_PSRAM);
    seen.certs_all = heap_tag_used(HEAP_CERTS);
}

static const shell_io_t io_console = {.name = "console", .console = true};
static const shell_io_t io_ssh = {.name = "ssh"};
static shell_t sh;
// Root's second shell, over SSH, session 2 (users.md §8.1).
static shell_t ssh_root = {.io = &io_ssh, .uid = 0, .user = "root", .slot = 2};

// `tls roots add test.example` to its question, answered `answer`. True if it got there.
static bool add(const char *answer) {
    out[0] = '\0';
    job_failed = false;
    job = NULL;
    asked = NULL;
    seen_reset();
    char args[] = " test.example";
    certadd_command(&sh, args);
    for (int i = 0; job && i < 10; i++)
        if (!job(&sh, job_arg, false))
            job = NULL;
    if (job || !asked) {
        fprintf(stderr, "%s", out);
        return false;
    }
    char a[8];
    snprintf(a, sizeof(a), "%s", answer);
    asked(&sh, a, asked_arg);
    if (heap_tag_used(HEAP_CERTS)) {            // the job and the question are freed
        fprintf(stderr, "certs still hold %zu bytes\n", heap_tag_used(HEAP_CERTS));
        return false;
    }
    return true;
}

// The file written holds these certificates, in order.
static bool written_holds(const cert_t *const *want, size_t n) {
    static uint8_t der[65536];
    certbundle_cert_t certs[4];
    const char *why = NULL;
    if (certbundle_parse(written, written_len, der, sizeof(der), certs, 4, &why) != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (certs[i].len != want[i]->len || memcmp(der + certs[i].off, want[i]->der, want[i]->len))
            return false;
    return true;
}

// --- tests -------------------------------------------------------------------------------------

// The whole run: the chain sent, root A fetched and proven, the twin looked for, and 'yes' writes
// a file of root A alone.
TEST(adds_a_fetched_root) {
    base_pem = NULL;
    pins = 0;
    CHECK(add("yes"));
    CHECK(!job_failed);
    CHECK_EQ(seen.opens, 2);
    CHECK_EQ(seen.gets, 2);
    CHECK(!strcmp(seen.urls[0], "http://ca.test/root_a.crt"));
    CHECK(!strcmp(seen.urls[1], "http://ca.test/inter_a.crt"));
    CHECK(strstr(out, "got SOS Test Root A") != NULL);
    CHECK(strstr(out, "added: TLS uses it") != NULL);
    CHECK_EQ(pins, 1);
    const cert_t *want[] = {&root_a};
    CHECK(written_holds(want, 1));
    CHECK_EQ(seen.written_from_pool, FILE_IN_POOL);
    CHECK_EQ(seen.stage_pool == HEAP_POOL_PSRAM, FILE_IN_POOL);
    CHECK(seen.synced && !seen.pinned_before_sync);
}

// The file must be on the card before its hash is kept. A heap too short for that is no error.
TEST(a_file_that_does_not_reach_the_card_is_not_approved) {
    base_pem = NULL;
    pins = 0;
    sync_says = FS_IO;
    add("yes");
    CHECK(strstr(out, "nothing approved (the file may have changed") != NULL);
    CHECK(strstr(out, "added:") == NULL);
    CHECK_EQ(pins, 0);
    sync_says = FS_NOMEM;
    CHECK(add("yes"));
    CHECK(strstr(out, "added: TLS uses it") != NULL);
    CHECK_EQ(pins, 1);
    sync_says = FS_OK;
}

// To an approved file: its certificates first, then root A.
TEST(adds_to_the_approved_file) {
    base_pem = "root_b";
    pins = 0;
    CHECK(add("yes"));
    CHECK_EQ(pins, 1);
    const cert_t *want[] = {&root_b, &root_a};
    CHECK(written_holds(want, 2));
    CHECK_EQ(seen.written_from_pool, FILE_IN_POOL);
    base_pem = NULL;
}

// The approval couldn't be saved: refused before it connects, or a restart would leave a file on
// the card that isn't the one approved.
TEST(refused_on_trial) {
    out[0] = '\0';
    job = NULL;
    asked = NULL;
    job_failed = false;
    on_trial = true;
    char args[] = "host.example";
    certadd_command(&sh, args);
    on_trial = false;
    CHECK(strstr(out, "tls roots add: on trial") != NULL);
    CHECK(job_failed && !job && !asked);
}

// `tls roots add` is root's on any channel: an ordinary user's shell, over SSH or on the console's
// channel, is refused before anything is fetched or asked, and nothing is written.
TEST(add_is_refused_to_an_ordinary_user) {
    base_pem = NULL;
    pins = 0;
    for (int on_console = 0; on_console < 2; on_console++) {
        shell_t user = {.io = on_console ? &io_console : &io_ssh, .uid = 1000, .user = "alice"};
        out[0] = '\0';
        job_failed = false;
        job = NULL;
        asked = NULL;
        seen_reset();
        char args[] = " test.example";
        certadd_command(&user, args);
        CHECK(job == NULL && asked == NULL);
        CHECK_EQ(seen.opens, 0);
        CHECK_EQ(pins, 0);
        CHECK(job_failed);
        CHECK(strstr(out, "tls roots add: needs root: log in as root (ssh root@<host>) or use the "
                          "serial console\n") != NULL);
    }
}

TEST(no_writes_nothing) {
    base_pem = NULL;
    pins = 0;
    written_len = 0;
    CHECK(add("no"));
    CHECK(strstr(out, "not added") != NULL);
    CHECK_EQ(pins, 0);
    CHECK_EQ(written_len, 0);
}

#ifdef SOS_CERTS_PSRAM
// --- over a PSRAM pool (test_certadd_psram; psram.md §7 phase 3, #1163) -------------------------
//
// Every case above runs again over a pool. Then: that the job and the question's certificate are
// in the pool, the old file's DER too, and the file written where the file layer takes PSRAM
// (FILE_IN_POOL); and that a full pool sends them to SRAM, counted as fallbacks, with the same
// result.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

TEST(the_job_and_the_question_are_in_the_pool) {
    size_t fb = heap_bulk_fallbacks();
    base_pem = "root_b";
    CHECK(add("yes"));
    CHECK_EQ(seen.job_pool, HEAP_POOL_PSRAM);
    CHECK_EQ(seen.extra_pool, HEAP_POOL_PSRAM);         // tls_open_ex() copies it (HEAP_NET)
    CHECK(seen.certs_in_pool > 30 * 1024);              // the job, and the question beside it
    CHECK_EQ(seen.certs_in_pool, seen.certs_all);
    CHECK_EQ(seen.written_from_pool, FILE_IN_POOL);     // the new file's buffer: ext4 only
    CHECK_EQ(heap_bulk_fallbacks(), fb);                // nothing went to SRAM, the DER neither
    const cert_t *want[] = {&root_b, &root_a};
    CHECK(written_holds(want, 2));
    base_pem = NULL;
}

TEST(a_full_pool_sends_them_to_sram) {
    fill_pool_but(0);
    size_t fb = heap_bulk_fallbacks();
    base_pem = "root_b";
    CHECK(add("yes"));
    CHECK_EQ(seen.job_pool, HEAP_POOL_SRAM);
    CHECK_EQ(seen.certs_in_pool, 0);
    CHECK(!seen.written_from_pool);
    CHECK(seen.certs_all > 30 * 1024);
    CHECK(heap_bulk_fallbacks() >= fb + 3);             // the job, the question, the old DER...
    const cert_t *want[] = {&root_b, &root_a};
    CHECK(written_holds(want, 2));
    base_pem = NULL;
    drain();
}
#endif

// `tls roots add test.example` started by `who`: what became of the job and the question.
static void start_add(shell_t *who) {
    out[0] = '\0';
    job_failed = false;
    job = NULL;
    asked = NULL;
    seen_reset();
    char args[] = " test.example";
    certadd_command(who, args);
    for (int i = 0; job && i < 10; i++)
        if (!job(who, job_arg, false))
            job = NULL;
}

// `holder` has its question open (the stand-in shell_ask() kept it in `asked`).
static void open_question(shell_t *holder) {
    start_add(holder);
    CHECK(!job && asked);
    holder->ask.fn = asked;
    holder->ask.arg = asked_arg;
    nth_clear();
    nth_bind(&sh);
    nth_bind(&ssh_root);
}

static void close_question(shell_t *holder) {
    char no[] = "no";
    if (holder->ask.fn) {
        shell_answer_fn fn = holder->ask.fn;
        void *arg = holder->ask.arg;
        holder->ask.fn = NULL;
        fn(holder, no, arg);
    }
    nth_clear();
    CHECK(heap_tag_used(HEAP_CERTS) == 0);
}

// One question at a time (docs/design/users.md §8.1): while a shell's `tls roots add` question is
// open, another shell's `tls roots add` is refused at its start, before anything is fetched and
// with the first one's question as it was: its answer still ends it cleanly. The other root shell
// is root over SSH, and the console's question is refused to it as its own is to the console.
static void a_second_add_is_refused_while_anothers_question_is_open(void) {
    nth_now_us = 0;
    sh.last_input_us = ssh_root.last_input_us = 0;
    open_question(&sh);
    shell_answer_fn first = sh.ask.fn;

    start_add(&ssh_root);
    CHECK(!job && !asked);                      // no fetch started, no question asked
    CHECK(job_failed);
    CHECK(strstr(out, "tls roots add: busy: console has a question open") != NULL);

    out[0] = '\0';
    job_failed = false;
    char again[] = " test.example";
    certadd_command(&sh, again);                // the shell that has it: told so, nothing dropped
    CHECK(!job && !asked && job_failed);
    CHECK(strstr(out, "a question of this shell's is open") != NULL);
    CHECK(sh.ask.fn == first);
    close_question(&sh);
    CHECK(add("no"));                           // and afterwards the command asks again

    // The other way: root over SSH holds it, the console is refused and told who.
    open_question(&ssh_root);
    start_add(&sh);
    CHECK(!job && !asked && job_failed);
    CHECK(strstr(out, "tls roots add: busy: root/2 has a question open") != NULL);
    close_question(&ssh_root);

    // An ordinary user is no holder to be taken from, nor does it take: not asked here, since the
    // command refuses it first (the rights gate); a question only a root shell holds is all that
    // is looked for.
}

// A question nobody has typed at for 5 minutes is taken over by another root shell asking for the
// same thing (users.md §8.1): the holder's callback hears NULL as at Ctrl-C and its terminal is
// told in one line who took it; before that the refusal says how long is left; typing at the
// holder starts the 5 minutes over.
static void an_idle_question_is_taken_over_by_another_root_shell(void) {
    const uint64_t MIN = 60ull * 1000000;
    nth_now_us = 100 * MIN;
    sh.last_input_us = ssh_root.last_input_us = nth_now_us;
    open_question(&sh);                         // the console's, posed now
    shell_answer_fn first = sh.ask.fn;

    nth_now_us += 4 * MIN + 59 * 1000000;       // 4:59 idle: refused, 0:01 left
    nth_told[0] = '\0';
    start_add(&ssh_root);
    CHECK(!job && !asked && job_failed);
    CHECK(strstr(out, "tls roots add: busy: console has a question open") != NULL);
    CHECK(strstr(out, "in 0:01") != NULL);
    CHECK(sh.ask.fn == first && !nth_told[0]);

    sh.last_input_us = nth_now_us;              // a key at the console: the 5 minutes start over
    nth_now_us += 4 * MIN;
    start_add(&ssh_root);
    CHECK(!job && !asked && job_failed && sh.ask.fn == first);
    CHECK(strstr(out, "in 1:00") != NULL);

    nth_now_us += MIN;                          // 5:00: taken
    start_add(&ssh_root);
    CHECK(!job_failed);
    CHECK(asked != NULL);                       // its own question, asked
    CHECK(sh.ask.fn == NULL);                   // the console's is gone, its callback told NULL
    CHECK(strstr(out, "took over the question of console") != NULL);
    CHECK(!strcmp(nth_told, "root/2 took over 'tls roots add': nothing typed here for 5 minutes; "
                            "its question is dropped"));
    ssh_root.ask.fn = asked;
    ssh_root.ask.arg = asked_arg;
    close_question(&ssh_root);

    // The same the other way: the console takes root/2's idle question.
    nth_now_us += 10 * MIN;
    ssh_root.last_input_us = nth_now_us;
    sh.last_input_us = nth_now_us;
    open_question(&ssh_root);
    nth_now_us += 5 * MIN;
    nth_told[0] = '\0';
    start_add(&sh);
    CHECK(!job_failed && asked && ssh_root.ask.fn == NULL);
    CHECK(strstr(nth_told, "console took over 'tls roots add'") != NULL);
    sh.ask.fn = asked;
    sh.ask.arg = asked_arg;
    close_question(&sh);

    // A shell's own question is never "taken": the message for it is the old one at any age.
    nth_now_us += 30 * MIN;
    open_question(&sh);
    nth_now_us += 30 * MIN;
    start_add(&sh);
    CHECK(job_failed && strstr(out, "a question of this shell's is open") != NULL);
    close_question(&sh);
}

int main(void) {
    wolfSSL_Init();
    sh.io = &io_console;
    root_a = load("root_a");
    inter_a = load("inter_a");
    leaf_a = load("leaf_a");
    root_b = load("root_b");
#ifdef SOS_CERTS_PSRAM
    fresh_pool();
#endif
    RUN(adds_a_fetched_root);
    RUN(a_file_that_does_not_reach_the_card_is_not_approved);
    RUN(adds_to_the_approved_file);
    RUN(add_is_refused_to_an_ordinary_user);
    RUN(no_writes_nothing);
    RUN(a_second_add_is_refused_while_anothers_question_is_open);
    RUN(an_idle_question_is_taken_over_by_another_root_shell);
    RUN(refused_on_trial);
#ifdef SOS_CERTS_PSRAM
    RUN(the_job_and_the_question_are_in_the_pool);
    RUN(a_full_pool_sends_them_to_sram);
#endif
    wolfSSL_Cleanup();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
