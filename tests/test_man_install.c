// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `man install` (src/man/man.c) through the file layer over its card in memory (src/fs/fs_mem.c;
// over ext4 as its twin), with a scripted HTTP client in place of
// src/net/http.c (#498): the archive comes from the firmware's own commit and nothing else (no
// second request to main on a 404, none at all for a build that isn't a commit); a download past
// MAN_ARCHIVE_MAX stops with nothing installed (F177); a --from file that isn't a page archive
// installs nothing and is kept (F176). The archive is a gzipped tar (#991), made here with zlib:
// it is downloaded whole, then checked whole (gzip's CRC, the tar, a whitelist of entries) before
// any page is written, so a bad or hostile archive, a stop or a card change before the pages are
// written, or too little heap installs nothing. A complete install keeps its archive as
// /sys/man.tgz and counts the pages it didn't have, removing them only for --clean on the console
// after 'yes' (#747, #979); user pages in /var/man are found and listed, never touched.
// src/core/repo_url.c builds the URL.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/repo_url.h"
#include "core/version.h"
#include "edit/edit.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_parse.h"
#include "man/man.h"
#include "net/http.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "fs/fs_mem.h"
#include "test.h"
#include "zlib.h"

// --- the firmware's version (core/version.h) ----------------------------------------------------

static char version[32] = "0123456789ab";
const char *const sos_version = version;

// --- what man.c uses besides the card --------------------------------------------------------------

static char out[8192];
static size_t out_len;
static int failed_calls;
static uint64_t clock_us;

uint64_t time_us_64(void) {
    return clock_us += 1000;
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// As shell_core.c's shell_eprintf(): at most 255 bytes a call, the rest cut (a message that runs
// past it loses its end on the board, #603's board run).
static void vsay(const char *fmt, va_list ap) {
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n > 0)
        shell_write(NULL, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vsay(fmt, ap);
    va_end(ap);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vsay(fmt, ap);
    va_end(ap);
}

// The record of changes: what was logged to the auth facility since start().
static char logged[2048];
void log_msg(int priority, const char *fmt, ...) {
    if (priority != (SOS_LOG_AUTH | SOS_LOG_NOTICE))
        return;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n, fmt, ap);
    va_end(ap);
    strncat(logged, "\n", sizeof(logged) - strlen(logged) - 1);
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    shell_write(sh, buf, len);
}

// The heap free, for man.c's check before it unpacks (core/heap.c's on the board).
static size_t heap_free_now;
size_t heap_free(void) { return heap_free_now; }

const void *shell_job_owner(shell_t *sh) { (void)sh; return (const void *)1; }
void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    shell_eprintf(sh, "%sbusy: %s is running in another shell\n", prefix, other);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *sh) { (void)sh; return 4096; }

// A job is stopped (Ctrl-C) at its step cancel_at (0: never), and the card changes from the
// card_change_at'th files_card_changed() call on (0: never).
static int cancel_at, card_change_at, card_checks;
// Or from the first step after this text was said (NULL: never), and the card changes then too
// with cancel_by_card.
// cancel_after_steps steps after it was said (0: the next step).
static const char *cancel_after;
static bool cancel_by_card;
static int cancel_after_steps, steps_since_said;
static const char *cancel_with;     // or before the first step that finds this path on the card
static bool exists(const char *path);

// Whether cancel_after was said, and enough steps ran since (counted once a step, here).
static bool said_long_enough(void) {
    if (!cancel_after || !strstr(out, cancel_after))
        return false;
    return steps_since_said++ >= cancel_after_steps;
}

static bool stop_now(int steps) {
    if (cancel_at && steps >= cancel_at)
        return true;
    if (cancel_with && exists(cancel_with))
        return true;
    return !cancel_by_card && said_long_enough();
}

static unsigned readies;                // steps that said they have more to do (#1079)
void shell_job_ready(shell_t *s) { (void)s; readies++; }

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 1; step(sh, arg, stop_now(steps)); steps++)
        if (steps >= 100000) {
            CHECK(!"the job never ended");
            return;
        }
}

// The question asked last (man install --clean's), answered by answer().
static const char *ask_prompt;
static shell_answer_fn ask_fn;
static void *ask_arg;
static int asks;

// Whose question ask_fn is: the shells' list (shell_nth(), question.c's one question at a time).
// A test that lets a question's session go (the answer arrives late, as if from a stopped job)
// clears it.
static const shell_t *ask_holder;
#define NTH_OWN_PENDING
#include "shell_nth_stub.h"
bool shell_question_pending(const shell_t *s, shell_answer_fn fn) {
    return ask_fn && ask_fn == fn && ask_holder == s;
}

void shell_ahead_drop(shell_t *sh) {
    memset(&sh->ahead, 0, sizeof(sh->ahead));
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn fn, void *arg) {
    (void)secret;
    ask_holder = sh;
    ask_prompt = prompt;
    ask_fn = fn;
    ask_arg = arg;
    asks++;
}

complete_dir_t shell_list_dir(shell_t *sh, const char *dir, complete_entry_fn fn, void *arg) {
    (void)sh, (void)dir, (void)fn, (void)arg;
    return (complete_dir_t)0;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

files_hold_t files_hold(void) { return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; }
bool files_card_changed(files_hold_t hold) {
    (void)hold;
    if (cancel_by_card && said_long_enough())
        return true;
    return card_change_at && ++card_checks >= card_change_at;
}

// A shell's cred, as files.c gives it: root's for a root shell, else a user's. With
// creds_as_user, the root shell too is a user's (a test that man.c asks as the shell where
// it should, and as the system where it should).
static bool creds_as_user;
const fs_cred_t *files_cred_of(uint16_t uid) { return uid ? &FS_USER : &FS_ROOT; }
const fs_cred_t *files_cred(const shell_t *sh) {
    return shell_is_root(sh) && !creds_as_user ? &FS_ROOT : &FS_USER;
}
static char shown[256];                 // the page edit_view_file() was given
void files_cat(shell_t *sh, const char *who, const char *arg) { (void)sh, (void)who, (void)arg; }

fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    (void)who;
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    char *end = self ? p + strlen(p) : strrchr(p, '/');
    for (char *s = p + 1; s && s <= end && *s; s++)
        if (*s == '/') {
            *s = '\0';
            (void)fs_mkdir(&FS_SYSTEM, p);
            *s = '/';
        }
    if (self)
        (void)fs_mkdir(&FS_SYSTEM, p);
    return FS_OK;
}

void edit_view_file(shell_t *sh, const char *path, const char *name) {
    (void)sh, (void)name;
    snprintf(shown, sizeof(shown), "%s", path);
}

// The kept copy's writes (man.c's weak man_kept_write()): the kept_writes_ok'th and later fail
// (-1: none fail).
static int kept_writes_ok = -1, kept_writes;
static size_t kept_prev, kept_least;           // of the writes but the last, the least

fs_err_t man_kept_write(fs_file_t *f, const void *buf, size_t n, size_t *wrote) {
    kept_least = kept_prev && (!kept_least || kept_prev < kept_least) ? kept_prev : kept_least;
    kept_prev = n;
    if (kept_writes++ >= kept_writes_ok && kept_writes_ok >= 0) {
        *wrote = 0;
        return FS_IO;
    }
    return fs_write(f, buf, n, wrote);
}

// The archive's reads (man.c's weak man_src_read()): once the write pass has started ("pages
// checked" said), the src_reads_ok'th read and later fail (-1: none fail).
static int src_reads_ok = -1, src_reads;

fs_err_t man_src_read(fs_file_t *f, void *buf, size_t n, size_t *got) {
    if (src_reads_ok >= 0 && strstr(out, "pages checked") && src_reads++ >= src_reads_ok) {
        *got = 0;
        return FS_IO;
    }
    return fs_read(f, buf, n, got);
}

// --- a scripted HTTP client (net/http.h) -------------------------------------------------------------

struct http_req {
    int status;
    size_t pos;
    bool started_body;
};

static int http_starts;                 // requests made
static char last_url[256];
static int answer_status = 200;
static const void *answer_body = "";
static size_t answer_len;
static http_resp_t resp;
static struct http_req the_req;

http_req_t *http_start(const http_opts_t *o, const char **err) {
    (void)err;
    http_starts++;
    snprintf(last_url, sizeof(last_url), "%s", o->url);
    the_req = (struct http_req){.status = answer_status};
    return &the_req;
}

http_state_t http_poll(http_req_t *r) {
    return r->pos >= answer_len && r->started_body ? HTTP_DONE : HTTP_BODY;
}

int http_read(http_req_t *r, void *buf, size_t len) {
    r->started_body = true;
    if (r->pos >= answer_len)
        return -1;
    size_t n = answer_len - r->pos < len ? answer_len - r->pos : len;
    if (n > 700)                        // in pieces, as from the network
        n = 700;
    memcpy(buf, (const uint8_t *)answer_body + r->pos, n);
    r->pos += n;
    return (int)n;
}

const http_resp_t *http_response(const http_req_t *r) {
    resp.status = r->status;
    return &resp;
}

const char *http_error(const http_req_t *r) { (void)r; return "failed"; }
void http_close(http_req_t *r) { (void)r; }

// --- helpers -------------------------------------------------------------------------------------

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static void start(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);           // stage.c's calls go through the layer to this card
    files_make_dirs(&FS_SYSTEM, CARD_CONF, true);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.login_user, "root");
    logged[0] = '\0';
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    http_starts = 0;
    last_url[0] = '\0';
    answer_status = 200;
    answer_body = "";
    answer_len = 0;
    cancel_at = card_change_at = card_checks = 0;
    cancel_after = NULL;
    cancel_by_card = false;
    cancel_after_steps = steps_since_said = 0;
    heap_free_now = 1024 * 1024;
    kept_writes_ok = -1;
    kept_writes = 0;
    kept_prev = kept_least = 0;
    src_reads_ok = -1;
    src_reads = 0;
    creds_as_user = false;
    ask_prompt = NULL;
    ask_fn = NULL;
    ask_arg = NULL;
    ask_holder = NULL;
    asks = 0;
    nth_clear();
    nth_bind(&sh);
    shown[0] = '\0';
    snprintf(version, sizeof(version), "0123456789ab");
}

static void finish(void) {
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);              // every job's block given back
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
}

static void man(const char *args) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", args);
    out_len = 0;
    out[0] = '\0';
    man_command(&sh, buf);
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static void write_file(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
}

// --- archives, made here as tools/man-bundle.sh makes them: ustar, gzipped ---------------------

typedef struct {
    const char *name;
    char type;                  // '0' a file, '5' a directory, '2' a symlink, 'L' a GNU long name
    const char *text;           // the data (NULL: none)
    size_t len;                 // its length, or 0 for strlen(text)
} entry_t;

typedef struct {
    uint8_t *data;
    size_t len;
} blob_t;

static void octal(char *field, size_t width, uint64_t v) {
    snprintf(field, width, "%0*llo", (int)width - 1, (unsigned long long)v);
}

// One ustar header block for `e` (whose data is `len` bytes) at `b`.
static void header(uint8_t *b, const entry_t *e, size_t len) {
    memset(b, 0, 512);
    snprintf((char *)b, 100, "%s", e->name);
    memcpy(b + 100, "0000644", 7);
    memcpy(b + 108, "0000000", 7);
    memcpy(b + 116, "0000000", 7);
    octal((char *)b + 124, 12, len);
    octal((char *)b + 136, 12, 0);
    b[156] = (uint8_t)e->type;
    memcpy(b + 257, "ustar", 6);
    memcpy(b + 263, "00", 2);
    memset(b + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++)
        sum += b[i];
    snprintf((char *)b + 148, 8, "%06o", sum);
    b[155] = ' ';
}

// The tar of `n` entries, ended by two zero blocks.
static blob_t tar_of(const entry_t *es, size_t n) {
    size_t cap = 1024;
    for (size_t i = 0; i < n; i++) {
        size_t len = es[i].text ? (es[i].len ? es[i].len : strlen(es[i].text)) : 0;
        cap += 512 + (len + 511) / 512 * 512;
    }
    blob_t t = {calloc(1, cap), 0};
    for (size_t i = 0; i < n; i++) {
        size_t len = es[i].text ? (es[i].len ? es[i].len : strlen(es[i].text)) : 0;
        header(t.data + t.len, &es[i], len);
        t.len += 512;
        if (len)
            memcpy(t.data + t.len, es[i].text, len);
        t.len += (len + 511) / 512 * 512;
    }
    t.len += 1024;
    return t;
}

// The fixture's own zlib memory: the host's, so making the archive doesn't touch SOS's heap
// figures (heap_free_now is 0 until start(), and zlib's big blocks would ask for SRAM's reserve).
static void *fixture_zalloc(void *opaque, unsigned items, unsigned size) {
    (void)opaque;
    return calloc(items, size);
}

static void fixture_zfree(void *opaque, void *p) {
    (void)opaque;
    free(p);
}

// `in` gzipped (zlib's gzip wrapper, as gzip -9n gives).
static blob_t gzip_of(blob_t in) {
    z_stream z = {.zalloc = fixture_zalloc, .zfree = fixture_zfree};   // zlib is built Z_SOLO
    CHECK(deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) == Z_OK);
    blob_t g = {malloc(deflateBound(&z, in.len)), 0};
    z.next_in = in.data;
    z.avail_in = (uInt)in.len;
    z.next_out = g.data;
    z.avail_out = (uInt)deflateBound(&z, in.len);
    CHECK(deflate(&z, Z_FINISH) == Z_STREAM_END);
    g.len = z.total_out;
    deflateEnd(&z);
    return g;
}

static blob_t tgz_of(const entry_t *es, size_t n) {
    blob_t t = tar_of(es, n);
    blob_t g = gzip_of(t);
    free(t.data);
    return g;
}

#define TGZ(...) tgz_of((const entry_t[]){__VA_ARGS__}, \
                        sizeof((const entry_t[]){__VA_ARGS__}) / sizeof(entry_t))

static const char ls_page[] = "NAME\n    ls - list a directory\n";
static const char cat_page[] = "NAME\n    cat - print\n";
#define LS  {"ls.txt", '0', ls_page, 0}
#define CAT {"cat.txt", '0', cat_page, 0}

static blob_t pages;                    // ls and cat, made once in main()

// The hash man.c checks a download against (the firmware's own, on the board): the archive
// serve() serves, unless a test changes it.
static uint8_t expected_sha[WC_SHA256_DIGEST_SIZE];
const uint8_t *man_archive_sha256(void) { return expected_sha; }

static void serve(blob_t b) {
    answer_body = b.data;
    answer_len = b.len;
    wc_Sha256 sha;
    CHECK(wc_InitSha256(&sha) == 0);
    wc_Sha256Update(&sha, b.data, (word32)b.len);
    CHECK(wc_Sha256Final(&sha, expected_sha) == 0);
    wc_Sha256Free(&sha);
}

static void put_file(const char *path, blob_t b) {
    CHECK_EQ(fs_mem_put(path, b.data, b.len), FS_OK);
}

// Whether the file at `path` holds exactly `b`.
static bool file_is(const char *path, blob_t b) {
    uint8_t *buf = malloc(b.len + 1);
    size_t n = 0;
    bool same = buf && fs_mem_get(path, buf, b.len + 1, &n) == FS_OK && n == b.len &&
                !memcmp(buf, b.data, n);
    free(buf);
    return same;
}

// Files left in the staging directory (none once a stage commits or aborts).
static int staged_left(void) {
    fs_dir_t d;
    fs_stat_t st;
    int n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, CARD_SYS "/tmp") != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// Pseudo-random letters and newlines: text gzip can't shrink much, so its download and its
// inflating take several steps.
static char *noise(size_t len, unsigned seed) {
    char *t = malloc(len + 1);
    for (size_t i = 0; i < len; i++) {
        seed = seed * 1103515245u + 12345u;
        t[i] = (i % 64 == 63) ? '\n' : (char)('a' + (seed >> 16) % 26);
    }
    t[len] = '\0';
    return t;
}

static const shell_io_t io_ssh = {.name = "ssh", .console = false};

static void answer(const char *text) {
    out_len = 0;
    out[0] = '\0';
    shell_answer_fn fn = ask_fn;
    ask_fn = NULL;
    ask_holder = NULL;
    CHECK(fn != NULL);
    if (!fn)
        return;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", text ? text : "");
    fn(&sh, text ? buf : NULL, ask_arg);
}

// The whole of a file, or "" (at most 4 KB here).
static const char *file_text(const char *path) {
    static char text[4096];
    text[0] = '\0';
    size_t got = 0;
    if (fs_mem_get(path, text, sizeof(text) - 1, &got) != FS_OK || got > sizeof(text) - 1)
        got = 0;
    text[got] = '\0';
    return text;
}

// --- tests ---------------------------------------------------------------------------------------

TEST(the_url_is_the_firmwares_commit) {
    char url[128];
    CHECK(repo_url("0123456789ab", "man/pages.tar.gz", url, sizeof(url)));
    CHECK(!strcmp(url, "https://raw.githubusercontent.com/j3m7/sos/0123456789ab/man/pages.tar.gz"));
    CHECK(repo_url("0123456789ab", "tz/zones.bundle", url, sizeof(url)));
    CHECK(!strcmp(url, "https://raw.githubusercontent.com/j3m7/sos/0123456789ab/tz/zones.bundle"));
    CHECK(!repo_url("0123456789ab-dirty", "man/pages.tar.gz", url, sizeof(url)) && !url[0]);
    CHECK(!repo_url("main", "man/pages.tar.gz", url, sizeof(url)));
    CHECK(!repo_url("0123456789ag", "man/pages.tar.gz", url, sizeof(url)));  // not hex
    CHECK(!repo_url("0123456789ab", "man/pages.tar.gz", url, 20) && !url[0]);  // too long
}

TEST(install_from_the_commit) {
    start();
    serve(pages);
    man("install");
    CHECK_EQ(http_starts, 1);
    CHECK(strstr(last_url, "/0123456789ab/man/pages.tar.gz") != NULL);
    CHECK(!strcmp(file_text(CARD_MAN_DIR "/ls.txt"), ls_page));
    CHECK(!strcmp(file_text(CARD_MAN_DIR "/cat.txt"), cat_page));
    const char *dl = strstr(out, "downloading "), *got = strstr(out, "downloaded 1 KB; checking");
    CHECK(dl && got && dl < got);
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(file_is(CARD_MAN_ARCHIVE, pages));             // the download, kept whole
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 0);
    finish();
}

// A commit GitHub doesn't have: the message, and no second request (no fallback to main).
TEST(a_404_tries_nothing_else) {
    start();
    answer_status = 404;
    man("install");
    CHECK_EQ(http_starts, 1);
    CHECK(strstr(last_url, "/main/") == NULL);
    CHECK(strstr(out, "no pages for this firmware (0123456789ab) on GitHub") != NULL);
    // The whole hint, not cut: root puts the archive in /var/conf, then installs it. Nothing of the
    // interim workflow (the inbox, a hash to compare) is left.
    CHECK(strstr(out, "from this machine, as root: tools/man-install.sh root@<host> puts the "
                      "archive in " CARD_CONF " and installs it\n"
                      "or put it in " CARD_CONF "/man.tgz yourself (root over SFTP) and, as "
                      "root: man install --from " CARD_CONF "/man.tgz\n") != NULL);
    CHECK(strstr(out, "inbox") == NULL && strstr(out, "sha256sum") == NULL);
    CHECK(!exists(CARD_MAN_DIR) && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 1);
    finish();
}

// A build that isn't a commit: no request at all.
TEST(a_dirty_build_asks_nothing) {
    start();
    snprintf(version, sizeof(version), "0123456789ab-dirty");
    man("install");
    CHECK_EQ(http_starts, 0);
    CHECK(strstr(out, "no pages for this firmware (0123456789ab-dirty)") != NULL);
    CHECK(strstr(out, "root: man install --from " CARD_CONF "/man.tgz\n") != NULL);
    CHECK_EQ(failed_calls, 1);
    finish();
}

// F177: a download past MAN_ARCHIVE_MAX stops, and nothing of it is installed or kept.
TEST(a_download_past_the_cap_stops) {
    start();
    size_t big = 300 * 1024;
    uint8_t *body = malloc(big);
    memcpy(body, pages.data, pages.len);                // a real archive's start, then more
    memset(body + pages.len, 'x', big - pages.len);
    serve((blob_t){body, big});
    man("install");
    CHECK(strstr(out, "over 256 KB: not the page archive") != NULL);
    CHECK(!exists(CARD_MAN_DIR) && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 1);
    free(body);
    finish();
}

// F176: --from a file that isn't a page archive installs nothing, says why, and stays; a real
// archive --from installs and stays too (#979).
TEST(from_a_file_that_is_not_an_archive) {
    start();
    write_file(CARD_CONF "/notes.txt", "my notes\nnothing like a page\n");
    man("install --from " CARD_CONF "/notes.txt");
    CHECK(strstr(out, CARD_CONF "/notes.txt: not in gzip format: nothing installed") != NULL);
    CHECK(exists(CARD_CONF "/notes.txt"));
    static uint8_t just_text[] = "just text\n";
    blob_t text = {just_text, 10};
    blob_t gz = gzip_of(text);                          // gzipped, but not a tar
    put_file(CARD_CONF "/text.gz", gz);
    man("install --from " CARD_CONF "/text.gz");
    CHECK(strstr(out, "nothing installed") != NULL);
    free(gz.data);
    blob_t none = tgz_of(NULL, 0);                      // a tar with no entry at all
    put_file(CARD_CONF "/none.tgz", none);
    man("install --from " CARD_CONF "/none.tgz");
    CHECK(strstr(out, "no <topic>.txt in it: not a page archive") != NULL);
    free(none.data);
    CHECK(!exists(CARD_MAN_DIR) && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(failed_calls, 3);
    put_file(CARD_CONF "/man.tgz", pages);
    man("install --from " CARD_CONF "/man.tgz");
    CHECK(strstr(out, "checking " CARD_CONF "/man.tgz\n2 pages checked; installing\n") != NULL);
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(file_is(CARD_CONF "/man.tgz", pages));       // the source stays (#979)
    CHECK(file_is(CARD_MAN_ARCHIVE, pages));            // and is kept
    CHECK_EQ(http_starts, 0);
    CHECK_EQ(staged_left(), 0);
    finish();
}

// Old pages in /sys/man: two the archive doesn't have, and things that aren't pages; and a user
// page in /var/man.
static void old_pages(void) {
    files_make_dirs(&FS_SYSTEM, CARD_MAN_DIR, true);
    write_file(CARD_MAN_DIR "/zz-old.txt", "NAME\n    zz-old - gone\n");
    write_file(CARD_MAN_DIR "/renamed.txt", "NAME\n    renamed - gone\n");
    write_file(CARD_MAN_DIR "/notes.md", "mine\n");                  // not *.txt
    write_file(CARD_MAN_DIR "/my notes.txt", "mine\n");              // not a topic
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, CARD_MAN_DIR "/sub.txt"), FS_OK);   // a directory
    write_file(CARD_MAN_DIR "/ls.txt", "old ls\n");                  // ext4 keeps case: the same
    files_make_dirs(&FS_SYSTEM, CARD_USER_MAN, true);
    write_file(CARD_USER_MAN "/mine.txt", "NAME\n    mine - my own page\n");
}

static bool others_kept(void) {
    return exists(CARD_MAN_DIR "/notes.md") && exists(CARD_MAN_DIR "/my notes.txt") &&
           exists(CARD_MAN_DIR "/sub.txt") && exists(CARD_USER_MAN "/mine.txt");
}

static bool old_kept(void) {
    return exists(CARD_MAN_DIR "/zz-old.txt") && exists(CARD_MAN_DIR "/renamed.txt");
}

// Nothing was installed over old_pages(): the old ls is still there, and no cat.
static bool untouched(void) {
    return !strcmp(file_text(CARD_MAN_DIR "/ls.txt"), "old ls\n") &&
           !exists(CARD_MAN_DIR "/cat.txt") && old_kept() && others_kept();
}

// #979: a complete install keeps its archive as /sys/man.tgz, from GitHub and --from alike;
// --from the kept copy reinstalls and keeps it; a partial install leaves the kept one alone. The
// bundle kept before #991 (/sys/man.bundle) goes at the first complete install.
TEST(an_install_keeps_the_archive) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_SYS, true);
    write_file(CARD_SYS "/man.bundle", "@@ ls\nNAME\n");
    serve(pages);
    man("install");
    CHECK(file_is(CARD_MAN_ARCHIVE, pages));
    CHECK(!exists(CARD_SYS "/man.bundle"));
    blob_t other = TGZ({"ls.txt", '0', "NAME\n    ls - other\n", 0});
    put_file(CARD_CONF "/man.tgz", other);
    man("install --from " CARD_CONF "/man.tgz");
    CHECK(file_is(CARD_MAN_ARCHIVE, other));
    CHECK(exists(CARD_CONF "/man.tgz"));
    man("install --from " CARD_MAN_ARCHIVE);
    CHECK(strstr(out, "1 page installed") != NULL);
    CHECK(file_is(CARD_MAN_ARCHIVE, other));
    CHECK_EQ(failed_calls, 0);
    size_t big = 300 * 1024;                            // past the cap: nothing kept
    uint8_t *body = calloc(1, big);
    serve((blob_t){body, big});
    man("install");
    CHECK(file_is(CARD_MAN_ARCHIVE, other));
    free(body);
    blob_t skips = TGZ(LS, {"Not A-topic.txt", '0', "text\n", 0});
    serve(skips);                                       // an entry refused: nothing kept
    man("install");
    CHECK(file_is(CARD_MAN_ARCHIVE, other));
    CHECK_EQ(staged_left(), 0);
    free(skips.data);
    free(other.data);
    finish();
}

// The kept copy's write fails partway. --from: the copy is dropped (an older kept archive stays
// as it was), every page still installs, and the old pages are still counted, from the topics
// installed rather than the kept file. A download, which goes nowhere else: nothing installed.
TEST(a_failed_kept_copy) {
    char *long_text = noise(8 * 1024, 1);               // several reads of the archive
    blob_t arc = TGZ({"long.txt", '0', long_text, 0}, LS, CAT);
    for (int had = 0; had < 2; had++) {
        start();
        old_pages();
        if (had)
            put_file(CARD_MAN_ARCHIVE, pages);
        put_file(CARD_CONF "/man.tgz", arc);
        kept_writes_ok = 1;                             // the second write fails
        man("install --from " CARD_CONF "/man.tgz");
        CHECK(strstr(out, "writing " CARD_MAN_ARCHIVE ": ") != NULL);
        CHECK(strstr(out, "(the archive won't be kept)") != NULL);
        CHECK(strstr(out, "3 pages installed") != NULL);
        CHECK(!strcmp(file_text(CARD_MAN_DIR "/ls.txt"), ls_page) && exists(CARD_MAN_DIR "/long.txt"));
        CHECK(had ? file_is(CARD_MAN_ARCHIVE, pages) : !exists(CARD_MAN_ARCHIVE));
        CHECK(strstr(out, "2 pages in " CARD_MAN_DIR " not in this archive") != NULL);
        CHECK(old_kept() && others_kept());
        CHECK_EQ(failed_calls, 0);
        CHECK_EQ(staged_left(), 0);
        finish();
    }
    for (int had = 0; had < 2; had++) {
        start();
        old_pages();
        if (had)
            put_file(CARD_MAN_ARCHIVE, pages);
        serve(arc);
        kept_writes_ok = 1;
        man("install");
        CHECK(strstr(out, "writing " CARD_MAN_ARCHIVE ": ") != NULL);
        CHECK(strstr(out, "nothing installed") != NULL);
        CHECK(strstr(out, "pages installed") == NULL);
        CHECK(untouched() && !exists(CARD_MAN_DIR "/long.txt"));
        CHECK(had ? file_is(CARD_MAN_ARCHIVE, pages) : !exists(CARD_MAN_ARCHIVE));
        CHECK_EQ(failed_calls, 1);
        CHECK_EQ(staged_left(), 0);
        finish();
    }
    free(arc.data);
    free(long_text);
}

// A download is written a whole block at a time, whatever the pieces it comes in.
TEST(a_download_is_written_in_blocks) {
    char *long_text = noise(30 * 1024, 1);
    blob_t arc = TGZ({"long.txt", '0', long_text, 0}, LS, CAT);
    CHECK(arc.len > 2 * 4096 && arc.len % 4096);
    start();
    serve(arc);
    man("install");
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(kept_writes, (int)((arc.len + 4095) / 4096));
    CHECK_EQ(kept_least, 4096);
    CHECK(file_is(CARD_MAN_ARCHIVE, arc) && exists(CARD_MAN_DIR "/long.txt"));
    int last = kept_writes;
    finish();
    for (int ok = 0; ok < last; ok++) {                 // each fails, the last one after the answer's end
        start();
        serve(arc);
        kept_writes_ok = ok;
        man("install");
        CHECK(strstr(out, "nothing installed") != NULL);
        CHECK_EQ(kept_writes, ok + 1);
        CHECK(!exists(CARD_MAN_ARCHIVE) && !exists(CARD_MAN_DIR "/long.txt"));
        CHECK_EQ(failed_calls, 1);
        CHECK_EQ(staged_left(), 0);
        finish();
    }
    free(arc.data);
    free(long_text);
}

// The archive is untrusted: beside a good page, each entry the whitelist refuses makes the whole
// install refused, with the entry named (filtered for the terminal) and no page touched.
TEST(a_refused_entry_installs_nothing) {
    static char big_page[64 * 1024 + 2];
    memset(big_page, 'x', sizeof(big_page) - 1);
    static char long_name[600];
    memset(long_name, 'a', sizeof(long_name) - 1);
    static char very_long[TAR_NAME_MAX + 20];           // past what the parser takes: refused
    memset(very_long, 'b', sizeof(very_long) - 1);
    const struct {
        entry_t e[2];
        const char *said;
    } cases[] = {
        {{{"sub/", '5', NULL, 0}}, "sub/: directory skipped"},
        {{{"link.txt", '2', NULL, 0}}, "link.txt: link skipped"},
        {{{"hard.txt", '1', NULL, 0}}, "hard.txt: link skipped"},
        {{{"../evil.txt", '0', "x\n", 0}}, "../evil.txt: not <topic>.txt at the top level"},
        {{{"a/b.txt", '0', "x\n", 0}}, "a/b.txt: not <topic>.txt at the top level"},
        {{{"/abs.txt", '0', "x\n", 0}}, "/abs.txt: not <topic>.txt at the top level"},
        {{{"./ls2.txt", '0', "x\n", 0}}, "./ls2.txt: not <topic>.txt at the top level"},
        {{{"notes.md", '0', "x\n", 0}}, "notes.md: not <topic>.txt at the top level"},
        {{{"bad\033[2Jname.txt", '0', "x\n", 0}}, "bad.[2Jname.txt: not <topic>.txt"},
        {{{"ls.txt", '0', "again\n", 0}}, "ls.txt: a second copy of a page"},
        {{{"LS.TXT", '0', "again\n", 0}}, "LS.TXT: not <topic>.txt at the top level"},
        {{{"huge.txt", '0', big_page, 0}}, "huge.txt: over 64 KB: not a page"},
        {{{"././@LongLink", 'L', long_name, 0}, {"short", '0', "x\n", 0}}, "aaaa"},
        {{{"././@LongLink", 'L', very_long, 0}, {"short", '0', "x\n", 0}}, "the entry at byte 2560: name too long"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        start();
        old_pages();
        entry_t es[3] = {LS, cases[i].e[0], cases[i].e[1]};
        blob_t arc = tgz_of(es, cases[i].e[1].name ? 3 : 2);
        serve(arc);
        man("install --clean");
        bool good = strstr(out, cases[i].said) &&
                    strstr(out, "/man/pages.tar.gz: 1 entry refused: nothing installed") &&
                    strstr(out, "pages installed") == NULL && untouched() &&
                    !exists(CARD_MAN_ARCHIVE) && failed_calls == 1 && asks == 0 &&
                    staged_left() == 0 && strchr(out, '\033') == NULL;
        if (!good)
            fprintf(stderr, "  case %zu (%s): %s\n", i, cases[i].said, out);
        CHECK(good);
        free(arc.data);
        finish();
    }
}

// Too many pages for one archive: refused too.
TEST(too_many_pages_are_refused) {
    start();
    entry_t es[193];
    static char names[193][16];
    for (int i = 0; i < 193; i++) {
        snprintf(names[i], sizeof(names[i]), "p%03d.txt", i);
        es[i] = (entry_t){names[i], '0', "NAME\n", 0};
    }
    blob_t arc = tgz_of(es, 193);
    serve(arc);
    man("install");
    CHECK(strstr(out, "p192.txt: too many pages") != NULL);
    CHECK(strstr(out, "nothing installed") != NULL && !exists(CARD_MAN_DIR));
    free(arc.data);
    finish();
}

// A damaged archive is found whole before any page is written: a bad CRC (found only at the end
// of the data), a cut download, a cut tar inside a good gzip, a zip bomb past MAN_INFLATED_MAX.
TEST(a_damaged_archive_installs_nothing) {
    blob_t arc = TGZ(LS, CAT);
    uint8_t *bad = malloc(arc.len);
    memcpy(bad, arc.data, arc.len);
    bad[arc.len - 6] ^= 0xff;                           // in the CRC-32 of the trailer
    blob_t tar = tar_of((const entry_t[]){LS, CAT}, 2);
    tar.len -= 1024 + 100;                              // the end blocks and a bit of cat's data
    blob_t cut_tar = gzip_of(tar);
    static char zeros[1100 * 1024];
    blob_t bomb = TGZ({"ls.txt", '0', zeros, sizeof(zeros)});
    const struct {
        blob_t b;
        const char *said;
    } cases[] = {
        {{bad, arc.len}, "CRC error: the data is corrupt: nothing installed"},
        {{arc.data, arc.len - 9}, ": nothing installed"},
        {cut_tar, ": nothing installed"},
        {bomb, "over 1 MB inflated: not a page archive: nothing installed"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        start();
        old_pages();
        serve(cases[i].b);
        man("install");
        bool good = strstr(out, cases[i].said) && untouched() && !exists(CARD_MAN_ARCHIVE) &&
                    failed_calls >= 1 && staged_left() == 0;
        if (!good)
            fprintf(stderr, "  case %zu: %s\n", i, out);
        CHECK(good);
        finish();
    }
    free(bad);
    free(arc.data);
    free(tar.data);
    free(cut_tar.data);
    free(bomb.data);
}

// A download that isn't byte for byte the archive of the firmware's commit (its SHA-256 differs:
// another archive, a changed byte) is refused before it is unpacked: nothing installed or kept.
TEST(a_download_with_another_hash_installs_nothing) {
    start();
    old_pages();
    serve(pages);
    expected_sha[0] ^= 1;                               // the firmware expects other bytes
    man("install");
    CHECK(strstr(out, "/man/pages.tar.gz: not this firmware's page archive (its SHA-256 differs): "
                      "nothing installed") != NULL);
    CHECK(strstr(out, "checking") == NULL);             // never unpacked
    CHECK(untouched() && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 1);
    put_file(CARD_CONF "/man.tgz", pages);             // --from isn't checked (console only)
    man("install --from " CARD_CONF "/man.tgz");
    CHECK(strstr(out, "2 pages installed") != NULL);
    finish();
}

// Not enough heap to unpack once the download is in: refused, nothing installed, the download
// dropped; --from is refused at the start.
TEST(too_little_heap_installs_nothing) {
    start();
    old_pages();
    heap_free_now = HEAP_RESERVE + GZ_HEAP;             // short of the parser and its buffers
    serve(pages);
    man("install");
    CHECK(strstr(out, "man install: not enough memory to unpack: needs ") != NULL);
    CHECK(untouched() && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 1);
    put_file(CARD_CONF "/man.tgz", pages);
    man("install --from " CARD_CONF "/man.tgz");
    CHECK(strstr(out, "not enough memory to unpack") != NULL);
    CHECK(untouched());
    finish();
}

// Another shell's big job (tar, gzip, fetch) holds the archive slot: refused at the start.
TEST(another_big_job_refuses_the_install) {
    start();
    CHECK(bigjob_try_begin("tar", (const void *)2) == NULL);
    serve(pages);
    man("install");
    CHECK(strstr(out, "man install: busy: tar is running in another shell") != NULL);
    CHECK_EQ(http_starts, 0);
    bigjob_end((const void *)2);
    man("install");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(bigjob_running() == NULL);                    // given back at the end
    finish();
}

// A plain install removes nothing and counts the pages the archive didn't have; with none, says
// nothing about them.
TEST(a_plain_install_removes_nothing) {
    start();
    old_pages();
    serve(pages);
    man("install");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(strstr(out, "man install: 2 pages in " CARD_MAN_DIR " not in this archive: "
                      "'man install --clean' removes them\n") != NULL);
    CHECK(old_kept() && others_kept());
    CHECK_EQ(asks, 0);
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_MAN_DIR "/zz-old.txt"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_MAN_DIR "/renamed.txt"), FS_OK);
    man("install");
    CHECK(strstr(out, "not in this archive") == NULL);
    finish();
}

// --clean lists the old pages and asks: anything but 'yes' (or Ctrl-C) removes none; 'yes'
// removes exactly those, from GitHub and --from (either order) alike.
TEST(clean_asks_then_removes_the_listed_pages) {
    static const char *const ways[] = {"install --clean",
                                       "install --clean --from " CARD_CONF "/man.tgz",
                                       "install --from " CARD_CONF "/man.tgz --clean"};
    for (int w = 0; w < 3; w++) {
        start();
        old_pages();
        serve(pages);
        put_file(CARD_CONF "/man.tgz", pages);
        man(ways[w]);
        CHECK(strstr(out, "2 pages installed") != NULL);
        CHECK(strstr(out, "pages in " CARD_MAN_DIR " not in this archive:\n") != NULL);
        CHECK(strstr(out, "  zz-old\n") != NULL && strstr(out, "  renamed\n") != NULL);
        CHECK(strstr(out, "  mine") == NULL && strstr(out, "  ls\n") == NULL);
        CHECK(ask_prompt && !strcmp(ask_prompt, "Remove these? Type 'yes': "));
        answer("no");
        CHECK(strstr(out, "nothing removed") != NULL);
        CHECK(old_kept() && others_kept());
        man(ways[w]);
        answer(NULL);                                   // Ctrl-C at the question
        CHECK(strstr(out, "nothing removed") != NULL);
        CHECK(old_kept());
        man(ways[w]);
        answer("YES");                                  // exactly 'yes'
        CHECK(old_kept());
        man(ways[w]);
        answer("yes");
        CHECK(strstr(out, "man install: removed 2 old pages: ") != NULL);
        CHECK(!exists(CARD_MAN_DIR "/zz-old.txt") && !exists(CARD_MAN_DIR "/renamed.txt"));
        CHECK(exists(CARD_MAN_DIR "/ls.txt") && exists(CARD_MAN_DIR "/cat.txt"));
        CHECK(others_kept());
        CHECK_EQ(failed_calls, 3);                              // each 'no', not the 'yes'
        man(ways[w]);                                   // nothing old: no question
        CHECK(strstr(out, "no old pages") != NULL);
        CHECK(ask_fn == NULL);
        finish();
    }
}

// An answer to a question that another install (a newer --clean, or a plain one from SSH)
// followed removes nothing; a card change while the question waits removes nothing.
TEST(clean_answers_only_its_own_question_on_its_card) {
    start();
    old_pages();
    serve(pages);
    sh.ahead.len = 1;                                   // typed during the install: dropped
    sh.ahead.lost = true;
    man("install --clean");
    CHECK(!sh.ahead.len && !sh.ahead.lost);
    shell_answer_fn first_fn = ask_fn;
    void *first_arg = ask_arg;
    ask_holder = NULL;                                  // its session ended: it holds nothing
    man("install --clean");
    ask_fn = first_fn;                                  // the first question's answer, late
    ask_arg = first_arg;
    answer("yes");
    CHECK(strstr(out, "another install ran since the list: nothing removed") != NULL);
    CHECK(old_kept());
    man("install --clean");                             // a plain install from SSH meanwhile
    sh.io = &io_ssh;
    shell_answer_fn fn = ask_fn;
    void *arg = ask_arg;
    ask_holder = NULL;
    man("install");
    sh.io = &io_console;
    ask_fn = fn;
    ask_arg = arg;
    answer("yes");
    CHECK(strstr(out, "another install ran since the list: nothing removed") != NULL);
    CHECK(old_kept());
    man("install --clean");
    card_change_at = card_checks + 1;                   // the next check sees another card
    answer("yes");
    CHECK(strstr(out, "the card changed: nothing removed") != NULL);
    CHECK(old_kept());
    finish();
}

// One question at a time (users.md §8.1): while one shell's "Remove these?" is open, another
// root shell's --clean is refused, saying who has it, and starts nothing (no download, no list);
// the first's answer still removes. A question dropped without an answer holds nothing.
TEST(a_second_clean_is_refused_while_the_first_question_is_open) {
    start();
    old_pages();
    serve(pages);
    man("install --clean");
    CHECK(ask_fn != NULL && ask_holder == &sh);
    static shell_t other;                               // a second root shell: root over SSH, slot 2
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    other.login_uid = SHELL_UID_ROOT;
    strcpy(other.login_user, "root");
    other.slot = 2;
    strcpy(other.cwd, "/");
    nth_bind(&other);
    shell_answer_fn fn = ask_fn;
    void *arg = ask_arg;
    int starts = http_starts;
    int fails = failed_calls;
    out_len = 0;
    out[0] = '\0';
    man_command(&other, strcpy((char[32]){0}, "install --clean"));
    CHECK(strstr(out, "man install --clean: busy: console has a question open: try again "
                      "when it is answered (or taken over: in 5:00 it has been idle for 5 minutes)\n") != NULL);
    CHECK_EQ(http_starts, starts);
    CHECK_EQ(failed_calls, fails + 1);
    CHECK(ask_fn == fn && ask_arg == arg && ask_holder == &sh);   // the first's question stands
    answer("yes");
    CHECK(strstr(out, "man install: removed 2 old pages: ") != NULL);
    CHECK(!exists(CARD_MAN_DIR "/zz-old.txt"));
    // Dropped unanswered (its session ended): the next --clean asks its own.
    write_file(CARD_MAN_DIR "/zz-old.txt", "NAME\n    zz-old - gone\n");
    man("install --clean");
    CHECK(ask_fn != NULL);
    ask_holder = NULL;
    out_len = 0;
    out[0] = '\0';
    man_command(&other, strcpy((char[32]){0}, "install --clean"));
    CHECK(strstr(out, "busy") == NULL);
    CHECK(ask_holder == &other);
    // The other way round: root over SSH holds the question and the console is refused, by name.
    out_len = 0;
    out[0] = '\0';
    man("install --clean");
    CHECK(strstr(out, "man install --clean: busy: root/2 has a question open: try again "
                      "when it is answered (or taken over: in 5:00 it has been idle for 5 minutes)\n") != NULL);
    // A plain install and a --from install ask nothing, so they are never refused for a question.
    answer(NULL);
    finish();
}

// An ordinary user's --clean (over SSH, or on the console's channel) installs without the clean
// part: no question, nothing removed, and the count says root removes them. Root over SSH is
// asked what to remove, as the console is (users.md §8.1: it removes pages from /sys).
TEST(clean_by_a_user_installs_without_it) {
    for (int channel = 0; channel < 2; channel++) {
        start();
        old_pages();
        sh.io = channel ? &io_console : &io_ssh;
        sh.login_uid = 1000;
        serve(pages);
        man("install --clean");
        CHECK(strstr(out, "man install: --clean needs root: installing without it") != NULL);
        CHECK(strstr(out, "2 pages installed") != NULL);
        CHECK(strstr(out, "'man install --clean' as root removes them") != NULL);
        CHECK_EQ(asks, 0);
        CHECK(old_kept() && others_kept());
        finish();
    }
}

TEST(clean_by_root_over_ssh_asks_and_removes) {
    start();
    old_pages();
    sh.io = &io_ssh;                                    // uid 0: root over SSH
    serve(pages);
    man("install --clean");
    CHECK(strstr(out, "needs root") == NULL);
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK_EQ(asks, 1);
    CHECK(ask_fn != NULL && ask_holder == &sh);
    answer("yes");
    CHECK(strstr(out, "man install: removed 2 old pages: ") != NULL);
    CHECK(!exists(CARD_MAN_DIR "/zz-old.txt") && !exists(CARD_MAN_DIR "/renamed.txt"));
    // The record names who: here root over SSH (this channel has no key to add).
    CHECK(strstr(logged, "man install: 2 pages installed in " CARD_MAN_DIR ", by root\n") != NULL);
    CHECK(strstr(logged, "man install --clean: 2 old pages removed from " CARD_MAN_DIR
                         ", by root\n") != NULL);
    finish();
}

TEST(from_is_roots_not_a_users) {
    for (int who = 0; who < 3; who++) {
        start();
        sh.io = who == 1 ? &io_console : &io_ssh;       // root over SSH, the console, a user
        sh.login_uid = who == 2 ? 1000 : SHELL_UID_ROOT;
        put_file(CARD_CONF "/man.tgz", pages);
        man("install --from " CARD_CONF "/man.tgz");
        if (who < 2) {
            CHECK(strstr(out, "2 pages installed") != NULL);
        } else {
            CHECK(strstr(out, "man install --from: needs root: log in as root (ssh root@<host>) "
                              "or use the serial console\n") != NULL);
            CHECK(strstr(out, "pages installed") == NULL);
        }
        finish();
    }
}

// More old pages than one question lists: the first MAN_CLEAN_MAX (64), "... and N more"; 'yes'
// removes those only, and the next --clean the rest.
TEST(many_old_pages_over_two_questions) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_MAN_DIR, true);
    char path[64];
    for (int i = 0; i < 70; i++) {
        snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
        write_file(path, "x\n");
    }
    serve(pages);
    man("install");
    CHECK(strstr(out, "70 pages in " CARD_MAN_DIR " not in this archive") != NULL);
    man("install --clean");
    CHECK(strstr(out, "  ... and 6 more") != NULL);
    answer("yes");
    CHECK(strstr(out, "removed 64 old pages: ") != NULL && strstr(out, ", ...\n") != NULL);
    int left = 0;
    for (int i = 0; i < 70; i++) {
        snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
        left += exists(path);
    }
    CHECK_EQ(left, 6);
    man("install --clean");
    answer("yes");
    CHECK(strstr(out, "removed 6 old pages: ") != NULL);
    CHECK(!exists(CARD_MAN_DIR "/old-page-00.txt") && !exists(CARD_MAN_DIR "/old-page-69.txt"));
    CHECK(exists(CARD_MAN_DIR "/ls.txt"));
    finish();
}

// The user's pages in /var/man: `man <topic>` finds one there, /sys/man wins on a name both
// have, and the list shows both, the user's under a heading of their own.
TEST(user_pages_in_var_man) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_USER_MAN, true);
    write_file(CARD_USER_MAN "/mine.txt", "NAME\n    mine - my own page\n");
    man("mine");                                        // only user pages: still found
    CHECK(!strcmp(shown, CARD_USER_MAN "/mine.txt"));
    man("");
    CHECK(strstr(out, "local pages (" CARD_USER_MAN "):\n  mine") != NULL);
    serve(pages);
    man("install");
    write_file(CARD_USER_MAN "/ls.txt", "NAME\n    ls - my ls notes\n");
    man("ls");
    CHECK(!strcmp(shown, CARD_MAN_DIR "/ls.txt"));
    man("mine");
    CHECK(!strcmp(shown, CARD_USER_MAN "/mine.txt"));
    man("nothing");
    CHECK(strstr(out, "no page for 'nothing'") != NULL);
    man("");
    const char *sys_ls = strstr(out, "  ls ");
    const char *local = strstr(out, "local pages (" CARD_USER_MAN "):\n");
    CHECK(sys_ls && local && sys_ls < local);
    CHECK(local && strstr(local, "  ls ") && strstr(local, "my ls notes"));
    CHECK(local && strstr(local, "  mine ") && strstr(local, "my own page"));
    CHECK(strstr(out, "  cat ") && strstr(out, "  cat ") < local);
    man("install --clean");                             // never looks in /var/man
    CHECK(strstr(out, "no old pages") != NULL);
    CHECK(exists(CARD_USER_MAN "/mine.txt") && exists(CARD_USER_MAN "/ls.txt"));
    finish();
}

// More pages than fit: each directory has room of its own, so the installed ones never push the
// user's out, and what isn't listed is counted. Pages come sorted.
TEST(the_list_has_room_for_each_directory) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_USER_MAN, true);
    files_make_dirs(&FS_SYSTEM, CARD_MAN_DIR, true);
    // 32 characters each: 93 fill the names' room (3072 bytes).
    for (int i = 0; i < 95; i++) {
        char path[96];
        snprintf(path, sizeof(path), CARD_MAN_DIR "/p%03d-456789012345678901234567890.txt", 94 - i);
        write_file(path, "NAME\n    p - installed\n");
    }
    write_file(CARD_USER_MAN "/zz.txt", "NAME\n    zz - my page\n");
    write_file(CARD_USER_MAN "/aa.txt", "NAME\n    aa - my first\n");
    readies = 0;
    man("");
    CHECK(strstr(out, "... and 2 more: only 93 are listed\n") != NULL);
    const char *first = strstr(out, "  p010-"), *second = strstr(out, "  p011-");
    CHECK(first && second && first < second);
    const char *local = strstr(out, "local pages (" CARD_USER_MAN "):\n  aa ");
    CHECK(local && strstr(local, "  zz           my page\n") && local > second);
    CHECK(strstr(out, "manual pages (") == out);
    CHECK(readies > 95 / 16 + 93 / 4);                  // no sleep between its steps
    finish();
}

// A capital in a page's file name: `man` could never open it, so it isn't listed either.
TEST(a_page_in_capitals_is_no_page) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_USER_MAN, true);
    write_file(CARD_USER_MAN "/Backup.txt", "NAME\n    backup - x\n");
    write_file(CARD_USER_MAN "/notes.TXT", "NAME\n    notes - x\n");
    write_file(CARD_USER_MAN "/mine.txt", "NAME\n    mine - x\n");
    man("");
    CHECK(strstr(out, "  mine ") != NULL);
    CHECK(!strstr(out, "backup") && !strstr(out, "notes"));
    man("Mine");                                        // the topic may be typed in any case
    CHECK(!strcmp(shown, CARD_USER_MAN "/mine.txt"));
    finish();
}

// Whose each call is (ext4.md §4.6 rule 9): the install writes /sys as the system from any
// shell, and removes the bundle kept before #991 so; the pages and the archive are read, and
// --clean's pages removed, as the shell. With the console's shell given a user's cred, the
// install still completes and the old bundle goes, while the removal after 'yes' is refused page
// by page (FS_ACCES); with the console's own cred it goes.
TEST(the_calls_go_as_the_shell_or_the_system) {
    start();
    old_pages();
    write_file(CARD_SYS "/man.bundle", "old bundle\n");
    creds_as_user = true;
    serve(pages);
    man("install --clean");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(strstr(out, "  zz-old\n") != NULL && strstr(out, "  renamed\n") != NULL);
    CHECK(!exists(CARD_SYS "/man.bundle"));
    answer("yes");
    CHECK(strstr(out, "man install: " CARD_MAN_DIR "/zz-old.txt: old page not removed: "
                      "permission denied\n") != NULL);    // FS_ACCES
    CHECK(strstr(out, "man install: removed") == NULL);
    CHECK(old_kept() && others_kept());
    man("ls");                                          // read as a user: shown
    CHECK(!strcmp(shown, CARD_MAN_DIR "/ls.txt"));
    man("");
    CHECK(strstr(out, "  ls ") != NULL && strstr(out, "  cat ") != NULL);
    put_file(CARD_CONF "/man.tgz", pages);
    man("install --from " CARD_CONF "/man.tgz");       // console only, read as its cred
    CHECK(strstr(out, "2 pages installed") != NULL);
    creds_as_user = false;
    man("install --clean");
    answer("yes");
    CHECK(strstr(out, "man install: removed 2 old pages: ") != NULL);
    CHECK(!exists(CARD_MAN_DIR "/zz-old.txt") && !exists(CARD_MAN_DIR "/renamed.txt"));
    finish();
}

// permissions.md §7: the path rule is gone. --from takes an archive from any path root can read
// (the inbox, the top of the card, /tmp, a spelling that goes round by "..", a relative name from
// the working directory); a file that isn't there is the layer's "no such file", not a refusal
// for its place, and nothing is installed or removed then.
// Root is told before a file that isn't root's alone to change is installed (the install still
// goes on): one line, and none for a root-owned file nobody else writes.
TEST(from_warns_root_about_a_file_others_can_write) {
    static const char word[] =
        "man install --from: warning: /man.tgz isn't root's, or group or others can write it: read it before you trust it\n";
    static const struct { uint16_t owner; unsigned mode; bool warns; } rows[] = {
        {0, 0644, false}, {0, 0600, false}, {0, 0664, true}, {0, 0666, true}, {1000, 0644, true},
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        start();
        put_file("/man.tgz", pages);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/man.tgz", rows[i].owner, rows[i].owner), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/man.tgz", (uint16_t)rows[i].mode), FS_OK);
        man("install --from /man.tgz");
        bool said_it = strstr(out, word) != NULL;
        if (said_it != rows[i].warns || !strstr(out, "2 pages installed")) {
            printf("row %u: warned %d, wanted %d\n%s", i, said_it, rows[i].warns, out);
            CHECK(0);
        }
        finish();
    }
}

TEST(from_takes_a_file_from_anywhere) {
    static const char *const from[][2] = {          // {cwd, name}
        {"/", "/var/inbox/man.tgz"}, {"/", "/man.tgz"}, {"/", "/tmp/man.tgz"},
        {"/", "/var/man.tgz"}, {"/", "/var/conf/../man.tgz"}, {"/", "/var/conf/../inbox/man.tgz"},
        {"/", "/sys/../man.tgz"}, {"/var/inbox", "../../man.tgz"}, {"/", "man.tgz"},
        {"/tmp", "man.tgz"}, {"/", CARD_CONF "/man.tgz"}, {"/", "/sys/x/man.tgz"},
    };
    for (unsigned i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
        start();
        files_make_dirs(&FS_SYSTEM, "/var/inbox", true);
        files_make_dirs(&FS_SYSTEM, "/tmp", true);
        files_make_dirs(&FS_SYSTEM, CARD_CONF, true);
        files_make_dirs(&FS_SYSTEM, CARD_SYS "/x", true);
        put_file("/var/inbox/man.tgz", pages);
        put_file("/man.tgz", pages);
        put_file("/tmp/man.tgz", pages);
        put_file("/var/man.tgz", pages);
        put_file(CARD_CONF "/man.tgz", pages);
        put_file(CARD_SYS "/x/man.tgz", pages);
        snprintf(sh.cwd, sizeof(sh.cwd), "%s", from[i][0]);
        char line[160];
        snprintf(line, sizeof(line), "install --from %s", from[i][1]);
        man(line);
        if (!strstr(out, "2 pages installed")) {
            printf("not installed: %s from %s\n%s", from[i][1], from[i][0], out);
            CHECK(0);
        }
        finish();
    }
    // A file that isn't there: the layer's words, nothing touched.
    start();
    old_pages();
    files_make_dirs(&FS_SYSTEM, "/tmp", true);
    man("install --from /tmp/nothing.tgz");
    CHECK(strstr(out, "man install: /tmp/nothing.tgz: no such file\n") != NULL);
    CHECK(strstr(out, "pages installed") == NULL);
    CHECK(untouched() && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(staged_left(), 0);
    finish();
}

// A partial install neither counts nor asks: past the cap, a refused entry, a file that isn't an
// archive, a 404.
TEST(a_partial_install_never_cleans) {
    start();
    old_pages();
    size_t big = 300 * 1024;                            // past the cap: stopped
    uint8_t *body = calloc(1, big);
    serve((blob_t){body, big});
    man("install --clean");
    CHECK(strstr(out, "not the page archive") != NULL);
    free(body);
    blob_t skips = TGZ(LS, {"Not/A-topic.txt", '0', "text\n", 0}, CAT);
    serve(skips);                                       // an entry refused
    man("install --clean");
    CHECK(strstr(out, "1 entry refused: nothing installed") != NULL);
    CHECK(strstr(out, "not in this archive") == NULL);
    free(skips.data);
    write_file(CARD_CONF "/notes.txt", "my notes\n");  // not an archive
    man("install --clean --from " CARD_CONF "/notes.txt");
    CHECK(strstr(out, "not in gzip format") != NULL);
    answer_status = 404;
    man("install --clean");
    CHECK_EQ(asks, 0);
    CHECK(untouched());
    finish();
}

// An archive whose download and whose passes take several job steps each: a long page of text
// gzip can't shrink much, then ls and cat.
static blob_t slow_archive(char **text) {
    *text = noise(60 * 1024, 7);
    return TGZ({"long.txt", '0', *text, 0}, LS, CAT);
}

// Ctrl-C or a card change while the archive comes in, or while the verify pass reads it (the
// connection closed, zlib's decoder and the parser held): nothing installed or kept, nothing
// staged left, every block given back (finish() checks), no count, no question.
TEST(a_stop_or_card_change_before_the_pages_installs_nothing) {
    char *text;
    blob_t arc = slow_archive(&text);
    // When: the download's second step; the first step of the verify pass.
    static const char *const after[] = {NULL, "downloaded "};
    for (int when = 0; when < 2; when++) {
        for (int how = 0; how < 2; how++) {
            start();
            old_pages();
            serve(arc);
            if (when == 0 && how == 0)
                cancel_at = 2;
            else if (when == 0)
                card_change_at = 2;
            cancel_after = after[when];
            cancel_after_steps = 1;                     // one step of the verify pass runs
            cancel_by_card = how;
            man("install --clean");
            bool good = strstr(out, "pages installed") == NULL && untouched() &&
                        !exists(CARD_MAN_DIR "/long.txt") && !exists(CARD_MAN_ARCHIVE) &&
                        staged_left() == 0 && strstr(out, "not in this archive") == NULL &&
                        asks == 0 && failed_calls == how && bigjob_running() == NULL &&
                        (when == 0) == (strstr(out, "downloaded ") == NULL) &&
                        strstr(out, "pages checked") == NULL;  // stopped inside the verify pass
            if (!good)
                fprintf(stderr, "  when %d how %d: %s\n", when, how, out);
            CHECK(good);
            finish();                                   // (checks the heap is given back)
        }
    }
    free(arc.data);
    free(text);
}

// Ctrl-C while the pages are written (the write pass): the pages before it are in place, the one
// under way is dropped, nothing is kept, counted or asked.
TEST(a_stop_while_the_pages_are_written) {
    char *text = noise(60 * 1024, 7);
    blob_t arc = TGZ(LS, CAT, {"long.txt", '0', text, 0});     // the long page last
    start();
    old_pages();
    serve(arc);
    cancel_with = CARD_MAN_DIR "/cat.txt";              // the second page is in place
    man("install --clean");
    cancel_with = NULL;
    CHECK(strstr(out, "pages installed in") == NULL);
    CHECK(!strcmp(file_text(CARD_MAN_DIR "/ls.txt"), ls_page));
    CHECK(!strcmp(file_text(CARD_MAN_DIR "/cat.txt"), cat_page));
    CHECK(!exists(CARD_MAN_DIR "/long.txt"));           // under way: dropped
    CHECK(strstr(out, "man install: 2 pages installed before it stopped; the others are the old "
                      "ones ('man install' again installs them all)\n") != NULL);
    CHECK(!exists(CARD_MAN_ARCHIVE) && staged_left() == 0 && asks == 0);
    CHECK(strstr(out, "not in this archive") == NULL);
    CHECK_EQ(failed_calls, 0);                          // Ctrl-C isn't a failure
    finish();
    free(arc.data);
    free(text);
}

// A card read error while the pages are written: the same, said, and a failure.
TEST(a_card_error_while_the_pages_are_written) {
    char *text = noise(60 * 1024, 7);
    blob_t arc = TGZ(LS, CAT, {"long.txt", '0', text, 0});
    start();
    old_pages();
    serve(arc);
    src_reads_ok = 3;                                   // the write pass's 4th read fails
    man("install --clean");
    CHECK(strstr(out, "the card failed a read or write") != NULL);     // FS_IO, named
    CHECK(strstr(out, "man install: 2 pages installed before it stopped") != NULL);
    CHECK(!strcmp(file_text(CARD_MAN_DIR "/ls.txt"), ls_page));
    CHECK(!exists(CARD_MAN_DIR "/long.txt"));
    CHECK(!exists(CARD_MAN_ARCHIVE) && staged_left() == 0 && asks == 0);
    CHECK(strstr(out, "not in this archive") == NULL);
    CHECK_EQ(failed_calls, 1);
    finish();
    free(arc.data);
    free(text);
}

// --from has the download's cap: a file over it isn't read at all (gzip may be endless zeros).
TEST(a_from_file_past_the_cap_is_refused) {
    start();
    size_t big = 256 * 1024 + 1;
    uint8_t *body = calloc(1, big);
    memcpy(body, pages.data, pages.len);
    put_file(CARD_CONF "/big.tgz", (blob_t){body, big});
    man("install --from " CARD_CONF "/big.tgz");
    CHECK(strstr(out, CARD_CONF "/big.tgz: over 256 KB: not a page archive: nothing installed")
          != NULL);
    CHECK(strstr(out, "checking") == NULL);
    CHECK(!exists(CARD_MAN_DIR) && !exists(CARD_MAN_ARCHIVE));
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(failed_calls, 1);
    free(body);
    finish();
}

// Many refused entries: the first 8 are named, the rest counted, so a crafted archive can't
// flood the terminal.
TEST(many_refused_entries_are_counted) {
    start();
    entry_t es[21] = {LS};
    static char names[20][16];
    for (int i = 0; i < 20; i++) {
        snprintf(names[i], sizeof(names[i]), "d%02d/", i);
        es[i + 1] = (entry_t){names[i], '5', NULL, 0};
    }
    blob_t arc = tgz_of(es, 21);
    serve(arc);
    man("install");
    CHECK(strstr(out, "d07/: directory skipped") != NULL);
    CHECK(strstr(out, "d08/") == NULL);
    CHECK(strstr(out, "man install: ... and 12 more refused\n") != NULL);
    CHECK(strstr(out, "20 entries refused: nothing installed") != NULL);
    CHECK(!exists(CARD_MAN_DIR));
    free(arc.data);
    finish();
}

// After 'yes', Ctrl-C or a card change during the removal: it stops there, with what went named
// and the rest left for the next --clean.
TEST(a_stop_or_card_change_stops_the_removal) {
    char path[64];
    for (int how = 0; how < 2; how++) {
        start();
        files_make_dirs(&FS_SYSTEM, CARD_MAN_DIR, true);
        for (int i = 0; i < 60; i++) {
            snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
            write_file(path, "x\n");
        }
        serve(pages);
        man("install --clean");
        CHECK(strstr(out, "  old-page-59\n") != NULL);
        card_checks = 0;
        if (how)
            card_change_at = 3;                         // checks: the answer, removal 1, 2
        else
            cancel_at = 2;                              // the removal's second step
        answer("yes");
        CHECK(strstr(out, how ? "card" : "stopped") != NULL);
        CHECK(strstr(out, "old pages may be left ('man install --clean' again removes them)")
              != NULL);
        int left = 0;
        for (int i = 0; i < 60; i++) {
            snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
            left += exists(path);
        }
        CHECK(left > 0 && left < 60);                   // one step's worth went
        char said[48];
        snprintf(said, sizeof(said), "removed %d old pages: ", 60 - left);
        CHECK(strstr(out, said) != NULL);
        CHECK(exists(CARD_MAN_DIR "/ls.txt") && exists(CARD_MAN_DIR "/cat.txt"));
        CHECK_EQ(failed_calls, 1);
        card_change_at = cancel_at = 0;                 // the next --clean finishes the job
        man("install --clean");
        answer("yes");
        snprintf(said, sizeof(said), "removed %d old pages: ", left);
        CHECK(strstr(out, said) != NULL);
        CHECK(!exists(CARD_MAN_DIR "/old-page-00.txt") && !exists(CARD_MAN_DIR "/old-page-59.txt"));
        finish();
    }
}

TEST_MAIN(
    pages = TGZ(LS, CAT);
    RUN(the_url_is_the_firmwares_commit);
    RUN(install_from_the_commit);
    RUN(a_404_tries_nothing_else);
    RUN(a_dirty_build_asks_nothing);
    RUN(a_download_past_the_cap_stops);
    RUN(from_a_file_that_is_not_an_archive);
    RUN(an_install_keeps_the_archive);
    RUN(a_failed_kept_copy);
    RUN(a_download_is_written_in_blocks);
    RUN(a_refused_entry_installs_nothing);
    RUN(too_many_pages_are_refused);
    RUN(a_damaged_archive_installs_nothing);
    RUN(a_download_with_another_hash_installs_nothing);
    RUN(too_little_heap_installs_nothing);
    RUN(another_big_job_refuses_the_install);
    RUN(a_plain_install_removes_nothing);
    RUN(clean_asks_then_removes_the_listed_pages);
    RUN(clean_answers_only_its_own_question_on_its_card);
    RUN(a_second_clean_is_refused_while_the_first_question_is_open);
    RUN(clean_by_a_user_installs_without_it);
    RUN(clean_by_root_over_ssh_asks_and_removes);
    RUN(from_is_roots_not_a_users);
    RUN(from_takes_a_file_from_anywhere);
    RUN(from_warns_root_about_a_file_others_can_write);
    RUN(a_partial_install_never_cleans);
    RUN(many_old_pages_over_two_questions);
    RUN(a_stop_or_card_change_before_the_pages_installs_nothing);
    RUN(a_stop_while_the_pages_are_written);
    RUN(a_card_error_while_the_pages_are_written);
    RUN(a_from_file_past_the_cap_is_refused);
    RUN(many_refused_entries_are_counted);
    RUN(a_stop_or_card_change_stops_the_removal);
#if !SOS_HAVE_PROGRAMS_ONLY         // there the program `man` shows the pages
    RUN(user_pages_in_var_man);
    RUN(the_list_has_room_for_each_directory);
    RUN(a_page_in_capitals_is_no_page);
    RUN(the_calls_go_as_the_shell_or_the_system);
#endif
    free(pages.data);
)
