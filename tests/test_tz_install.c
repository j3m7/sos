// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `timectl zone install` (src/time/tzzone.c) on real FatFs, with a scripted HTTP client in place of
// src/net/http.c (#994): the download is tz/zones.bundle.gz at the firmware's own commit, taken
// whole into memory (at most TZZONE_GZ_MAX), checked against the SHA-256 the firmware embeds
// (cmake/bundle_hashes.cmake), then inflated into /sys/tmp and put in place as a plain bundle,
// at most TZZONE_SIZE_MAX unpacked. A wrong hash, a download past the cap, a file that isn't
// gzip or is damaged, one that inflates past the cap, too little heap at either check (the
// download's buffer before the request, zlib's decoder after the connection closes), a 404, or
// Ctrl-C installs nothing and leaves nothing staged. `--from` takes a plain bundle or a gzipped
// one (told apart by gzip's first two bytes), unchecked against the hash. The committed bundle
// and its .gz are what the tests install.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "ff.h"
#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/settings.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/version.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/sdcard.h"
#include "net/http.h"
#include "shell/shell.h"
#include "time/timesync.h"
#include "time/tzzone.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"
#include "test.h"
#include "zlib.h"

#define GZ_CAP  (16 * 1024)             // tzzone.c's TZZONE_GZ_MAX
#define SIZE_CAP (64 * 1024)            // tzzone.c's TZZONE_SIZE_MAX

// --- the firmware's version (core/version.h) ----------------------------------------------------

static char version[32] = "0123456789ab";
const char *const sos_version = version;

// --- what tzzone.c uses besides FatFs -------------------------------------------------------------

static char out[8192];
static size_t out_len;
static int failed_calls;
static uint64_t clock_us, clock_tick = 1000;     // each look at the clock moves it on

uint64_t time_us_64(void) {
    return clock_us += clock_tick;
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// As shell_core.c's shell_eprintf(): at most 255 bytes a call, the rest cut.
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

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    shell_write(sh, buf, len);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
    fsck_disk_reads_left = -1;          // a card that failed a read answers again for the cleanup
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *sh) { (void)sh; return 4096; }

// The heap free (core/heap.c's on the board): tzzone.c's checks, and heap_alloc_reserved()'s.
static size_t heap_free_now;
size_t heap_free(void) { return heap_free_now; }

// A job is stopped (Ctrl-C) at its step cancel_at (0: never). before_step, if set, runs before
// each step with its number (from 1).
static int cancel_at, steps_run;
static void (*before_step)(int step);

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    steps_run = 1;
    for (int steps = 1; (before_step ? before_step(steps) : (void)0),
                        step(sh, arg, cancel_at && steps >= cancel_at); steps++) {
        steps_run = steps + 1;
        if (steps >= 20000) {
            CHECK(!"the job never ended");
            return;
        }
    }
}

static sos_config_t config;
sos_config_t *settings(void) { return &config; }
bool shell_require_admin(shell_t *sh) { return sh->io->admin; }
void shell_save_settings(shell_t *sh) { (void)sh; }
void log_msg(int priority, const char *fmt, ...) { (void)priority, (void)fmt; }
bool timesync_clock_set(void) { return false; }

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

const char *files_error(FRESULT fr) {
    static char text[32];
    snprintf(text, sizeof(text), "FatFs error %d", fr);
    return text;
}
// files.c's rule: the console's shell is FS_CONSOLE, any other FS_USER. Counted: the --from
// file is the person's, read and removed as their shell.
static int creds_asked;
const fs_cred_t *files_cred(const shell_t *s) {
    creds_asked++;
    return s && s->io && s->io->admin ? &FS_CONSOLE : &FS_USER;
}

static int holds;                       // files_hold()s not yet given back
files_hold_t files_hold(void) { holds++; return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; holds--; }
bool files_card_changed(files_hold_t hold) { (void)hold; return false; }

fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    (void)who;
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    char *end = self ? p + strlen(p) : strrchr(p, '/');
    for (char *s = p + 1; s && s <= end && *s; s++)
        if (*s == '/') {
            *s = '\0';
            f_mkdir(p);
            *s = '/';
        }
    if (self)
        f_mkdir(p);
    return FS_OK;
}

// --- a scripted HTTP client (net/http.h) -------------------------------------------------------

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
static size_t answer_chunk;             // the most one http_read() gives (several steps' worth)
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
    if (n > answer_chunk)
        n = answer_chunk;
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

// The hash the firmware expects (tzzone.c's weak tzzone_bundle_sha256()): serve() sets it to the
// served bytes', as the firmware's would be for its commit's file.
static uint8_t expected_sha[WC_SHA256_DIGEST_SIZE];
const uint8_t *tzzone_bundle_sha256(void) { return expected_sha; }

// --- helpers -------------------------------------------------------------------------------------

#define SECTORS (1u << 18)

typedef struct {
    uint8_t *data;
    size_t len;
} blob_t;

static const shell_io_t io_console = {.name = "console", .admin = true};
static shell_t sh;
static fsck_disk_t *disk;
static blob_t bundle, bundle_gz;        // the committed tz/zones.bundle and its .gz

static blob_t read_host(const char *path) {
    blob_t b = {0};
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return b;
    fseek(f, 0, SEEK_END);
    b.len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    b.data = malloc(b.len + 1);
    CHECK(fread(b.data, 1, b.len, f) == b.len);
    b.data[b.len] = '\0';
    fclose(f);
    return b;
}

static blob_t gzip_of(const void *data, size_t len) {
    z_stream z = {.zalloc = gz_zalloc, .zfree = gz_zfree};     // zlib is built Z_SOLO
    CHECK(deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) == Z_OK);
    size_t cap = deflateBound(&z, len);
    blob_t g = {malloc(cap), 0};
    z.next_in = data;
    z.avail_in = (uInt)len;
    z.next_out = g.data;
    z.avail_out = (uInt)cap;
    CHECK(deflate(&z, Z_FINISH) == Z_STREAM_END);
    g.len = z.total_out;
    deflateEnd(&z);
    return g;
}

// Pseudo-random bytes: gzip can't shrink them.
static uint8_t *noise(size_t len) {
    uint8_t *t = malloc(len);
    uint32_t x = 12345;
    for (size_t i = 0; i < len; i++) {
        x = x * 1103515245u + 12345u;
        t[i] = (uint8_t)(x >> 16);
    }
    return t;
}

static void serve(const void *data, size_t len) {
    answer_body = data;
    answer_len = len;
    wc_Sha256 sha;
    CHECK(wc_InitSha256(&sha) == 0);
    wc_Sha256Update(&sha, data, (word32)len);
    CHECK(wc_Sha256Final(&sha, expected_sha) == 0);
    wc_Sha256Free(&sha);
}

static void start(void) {
    disk = fsck_disk_format(SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    fs_init(&fs_fat_backend);           // stage.c's calls go through the layer to this card
    files_make_dirs(&FS_SYSTEM, CARD_INBOX, true);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    creds_asked = 0;
    http_starts = 0;
    last_url[0] = '\0';
    answer_status = 200;
    answer_chunk = 1024;
    serve(bundle_gz.data, bundle_gz.len);
    cancel_at = steps_run = 0;
    before_step = NULL;
    clock_tick = 1000;
    heap_free_now = 1024 * 1024;
    memset(&config, 0, sizeof(config));
    snprintf(version, sizeof(version), "0123456789ab");
}

static int staged_left(void) {
    DIR d;
    FILINFO fi;
    int n = 0;
    if (f_opendir(&d, CARD_SYS "/tmp") != FR_OK)
        return 0;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
    return n;
}

static void finish(void) {
    CHECK_EQ(staged_left(), 0);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);              // every block given back
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    CHECK_EQ(holds, 0);                                 // every files hold given back
    fsck_disk_reads_left = -1;
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static void tz(const char *args) {
    out_len = 0;
    out[0] = '\0';
    tzzone_command(&sh, args);
}

static void write_file(const char *path, const void *data, size_t len) {
    FIL f;
    UINT wrote;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, data, (UINT)len, &wrote) == FR_OK && wrote == len);
    f_close(&f);
}

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

// Whether the card's bundle is the committed one, byte for byte.
static bool installed(void) {
    FIL f;
    if (f_open(&f, TZZONE_BUNDLE, FA_READ) != FR_OK)
        return false;
    bool same = f_size(&f) == bundle.len;
    uint8_t buf[1024];
    size_t at = 0;
    UINT got;
    while (same && f_read(&f, buf, sizeof(buf), &got) == FR_OK && got) {
        same = !memcmp(buf, bundle.data + at, got);
        at += got;
    }
    f_close(&f);
    return same && at == bundle.len;
}

// Nothing installed, nothing staged; said why (want), and failed once.
static void nothing_installed(const char *want) {
    bool good = !exists(TZZONE_BUNDLE) && staged_left() == 0 && strstr(out, want) != NULL &&
                failed_calls == 1 && strstr(out, "zones, in") == NULL;
    if (!good)
        fprintf(stderr, "  wanted \"%s\": %s", want, out);
    CHECK(good);
}

// --- tests ---------------------------------------------------------------------------------------

TEST(the_download_is_the_commits_gzipped_bundle) {
    start();
    answer_chunk = 64;                                  // a step reads about 1 KB
    tz("install");
    CHECK(!strcmp(last_url, "https://raw.githubusercontent.com/j3m7/sos/0123456789ab/"
                            "tz/zones.bundle.gz"));
    CHECK(installed());                                 // inflated: the plain bundle on the card
    CHECK(strstr(out, "downloading ") != NULL);
    CHECK(strstr(out, " zones, in " TZZONE_BUNDLE "\n") != NULL);
    CHECK_EQ(failed_calls, 0);
    CHECK(steps_run > 2);                               // the download took several steps
    finish();
}

TEST(a_download_with_another_hash_installs_nothing) {
    start();
    expected_sha[0] ^= 1;                               // the firmware expects other bytes
    tz("install");
    nothing_installed("isn't this firmware's zone bundle (its SHA-256 differs)");
    finish();
}

TEST(a_download_past_the_cap_stops) {
    start();
    uint8_t *big = noise(GZ_CAP + 1);
    serve(big, GZ_CAP + 1);
    tz("install");
    nothing_installed("over 16 KB: not a zone bundle");
    finish();
    start();
    serve(big, GZ_CAP);                                 // at the cap: downloaded, then refused
    tz("install");                                      // as what it is (not gzip)
    nothing_installed("not a zone bundle (");
    CHECK(strstr(out, "over 16 KB") == NULL);
    finish();
    free(big);
}

TEST(a_download_that_is_not_a_gzipped_bundle_installs_nothing) {
    start();
    serve(bundle.data, 4096);                           // the plain bundle: matching hash, not gzip
    tz("install");
    nothing_installed("not a zone bundle (");
    finish();
    start();
    serve(bundle_gz.data, bundle_gz.len - 9);           // cut short: its CRC and length missing
    tz("install");
    nothing_installed("not a zone bundle (");
    finish();
    start();
    blob_t hello = gzip_of("hello\n", 6);               // gzip, but not a bundle
    serve(hello.data, hello.len);
    tz("install");
    nothing_installed("what came isn't a zone bundle");
    finish();
    free(hello.data);
}

TEST(a_download_that_inflates_past_the_cap_installs_nothing) {
    start();
    uint8_t *zeros = calloc(1, SIZE_CAP + 1);
    blob_t bomb = gzip_of(zeros, SIZE_CAP + 1);         // tiny gzipped, over the cap unpacked
    CHECK(bomb.len < GZ_CAP);
    serve(bomb.data, bomb.len);
    tz("install");
    nothing_installed("not a zone bundle (over 64 KB unpacked)");
    finish();
    free(bomb.data);
    free(zeros);
}

TEST(too_little_heap_installs_nothing) {
    // Before the request: no room for the download's buffer and HEAP_RESERVE.
    start();
    heap_free_now = HEAP_RESERVE + GZ_CAP;
    tz("install");
    nothing_installed("not enough memory for the download");
    CHECK_EQ(http_starts, 0);
    finish();
    // After the download: room for the buffer, none for zlib's decoder and HEAP_RESERVE.
    start();
    heap_free_now = HEAP_RESERVE + GZ_HEAP - 1;
    tz("install");
    nothing_installed("not enough memory to unpack");
    CHECK_EQ(http_starts, 1);
    finish();
    // Just enough for each.
    start();
    heap_free_now = HEAP_RESERVE + GZ_HEAP;
    tz("install");
    CHECK(installed());
    finish();
}

TEST(a_404_says_how_else) {
    start();
    answer_status = 404;
    tz("install");
    nothing_installed("no zone bundle for this firmware (0123456789ab) on GitHub");
    CHECK(strstr(out, "timectl zone install --from") != NULL);
    CHECK_EQ(http_starts, 1);
    finish();
}

TEST(a_build_that_is_not_a_commit_downloads_nothing) {
    start();
    snprintf(version, sizeof(version), "v0.1.0-3-g0123456789ab-dirty");
    tz("install");
    nothing_installed("not a commit");
    CHECK_EQ(http_starts, 0);
    finish();
}

TEST(ctrl_c_during_the_download_installs_nothing) {
    start();
    answer_chunk = 64;                                  // a step reads about 1 KB
    cancel_at = 2;
    tz("install");
    CHECK(!exists(TZZONE_BUNDLE));
    CHECK(strstr(out, "zones, in") == NULL);
    finish();
}

TEST(an_install_replaces_the_cards_bundle) {
    start();
    files_make_dirs(&FS_SYSTEM, TZZONE_DIR, true);
    write_file(TZZONE_BUNDLE, "old\n", 4);
    tz("install");
    CHECK(installed());
    finish();
    start();                                            // and a failed one leaves it as it was
    files_make_dirs(&FS_SYSTEM, TZZONE_DIR, true);
    write_file(TZZONE_BUNDLE, bundle.data, bundle.len);
    expected_sha[0] ^= 1;
    tz("install");
    CHECK(installed());
    CHECK_EQ(failed_calls, 1);
    finish();
}

TEST(from_a_plain_or_gzipped_file) {
    start();
    write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_INBOX "/zones.bundle");
    CHECK(installed());
    CHECK(!exists(CARD_INBOX "/zones.bundle"));
    CHECK(strstr(out, "removed " CARD_INBOX "/zones.bundle") != NULL);
    CHECK_EQ(http_starts, 0);
    finish();
    start();
    expected_sha[0] ^= 1;                               // --from isn't checked against the hash
    write_file(CARD_INBOX "/zones.bundle.gz", bundle_gz.data, bundle_gz.len);
    tz("install --from " CARD_INBOX "/zones.bundle.gz");
    CHECK(installed());
    CHECK(!exists(CARD_INBOX "/zones.bundle.gz"));
    CHECK_EQ(failed_calls, 0);
    finish();
}

// The file given is the console's to read and remove (files_cred()): one in /sys, where only the
// console (or SOS) may change anything, is removed once the bundle is in place. The bundle itself
// is read and written as FS_SYSTEM, whichever shell asks.
TEST(from_a_file_read_and_removed_as_the_consoles) {
    start();
    files_make_dirs(&FS_SYSTEM, CARD_SYS "/x", true);
    write_file(CARD_SYS "/x/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_SYS "/x/zones.bundle");
    CHECK(installed());
    CHECK(!exists(CARD_SYS "/x/zones.bundle"));
    CHECK(strstr(out, "removed " CARD_SYS "/x/zones.bundle") != NULL);
    CHECK(creds_asked >= 2);                            // the stat and open, and the remove
    CHECK_EQ(failed_calls, 0);
    finish();
    start();                                            // the download asks for no shell's cred
    tz("install");
    CHECK(installed());
    CHECK_EQ(creds_asked, 0);
    finish();
}

// The root, which FatFs read no entry for, in f_stat()'s words; a ':', FatFs's drive prefix
// (FR_INVALID_DRIVE then), is an invalid name through the layer (decision 25); a directory is no
// such file.
TEST(from_the_root_a_colon_or_a_directory_is_refused) {
    char want[96];
    start();
    tz("install --from /");
    snprintf(want, sizeof(want), "timectl zone install: /: FatFs error %d\n", FR_INVALID_NAME);
    CHECK(strstr(out, want) != NULL);
    CHECK_EQ(failed_calls, 1);
    finish();
    start();
    tz("install --from " CARD_INBOX "/a:b");
    snprintf(want, sizeof(want), "timectl zone install: " CARD_INBOX "/a:b: FatFs error %d\n",
             FR_INVALID_NAME);
    CHECK(strstr(out, want) != NULL);
    CHECK_EQ(failed_calls, 1);
    finish();
    start();                                            // a directory: no such file
    tz("install --from " CARD_INBOX);
    snprintf(want, sizeof(want), "timectl zone install: " CARD_INBOX ": FatFs error %d\n",
             FR_NO_FILE);
    CHECK(strstr(out, want) != NULL);
    finish();
}

// Lines come as FatFs's f_gets() gave them on the board (fs_gets()): at most 4 bytes short of
// the 160-byte buffer (TZBUNDLE_READ_MAX), so a header of 155 characters and its newline is read
// whole, and one of 156 is a long line, which no bundle starts with. A longer line is skipped
// whole: one line, not one per piece.
static void install_text(const char *text) {
    write_file(CARD_INBOX "/t.bundle", text, strlen(text));
    tz("install --from " CARD_INBOX "/t.bundle");
}

TEST(lines_are_read_as_f_gets_read_them) {
    static char text[1024];
    for (int len = 155; len <= 156; len++) {
        start();
        int head = snprintf(text, sizeof(text), "# tzdata 2026f: ");
        snprintf(text + head, sizeof(text) - (size_t)head, "%0*d\nUTC UTC0\n", len - head, 0);
        install_text(text);
        if (len == 155) {
            CHECK(strstr(out, "tzdata 2026f, 1 zones, in " TZZONE_BUNDLE "\n") != NULL);
            CHECK_EQ(failed_calls, 0);
        } else {
            nothing_installed("what came isn't a zone bundle (0 zones, 0 other lines)");
        }
        finish();
    }
    start();
    snprintf(text, sizeof(text), "# tzdata 2026f: x\n%0*d Fake/Zone UTC0\nUTC UTC0\n", 400, 0);
    install_text(text);
    nothing_installed("what came isn't a zone bundle (1 zones, 1 other lines)");
    finish();
}

TEST(from_a_bad_gzipped_file_installs_nothing_and_keeps_it) {
    start();
    write_file(CARD_INBOX "/cut.gz", bundle_gz.data, bundle_gz.len - 9);
    tz("install --from " CARD_INBOX "/cut.gz");
    nothing_installed("not a zone bundle (");
    CHECK(exists(CARD_INBOX "/cut.gz"));
    finish();
    start();
    uint8_t *big = noise(GZ_CAP + 1);
    big[0] = 0x1f, big[1] = 0x8b;                       // gzip's magic, past the gzipped cap
    write_file(CARD_INBOX "/big.gz", big, GZ_CAP + 1);
    tz("install --from " CARD_INBOX "/big.gz");
    nothing_installed("over 16 KB gzipped: not a zone bundle");
    CHECK(exists(CARD_INBOX "/big.gz"));
    finish();
    free(big);
    start();
    uint8_t *zeros = calloc(1, SIZE_CAP + 1);
    blob_t bomb = gzip_of(zeros, SIZE_CAP + 1);
    write_file(CARD_INBOX "/bomb.gz", bomb.data, bomb.len);
    tz("install --from " CARD_INBOX "/bomb.gz");
    nothing_installed("over 64 KB unpacked");
    finish();
    free(bomb.data);
    free(zeros);
    start();                                            // too little heap for the decoder
    heap_free_now = HEAP_RESERVE + GZ_HEAP - 1;
    write_file(CARD_INBOX "/zones.bundle.gz", bundle_gz.data, bundle_gz.len);
    tz("install --from " CARD_INBOX "/zones.bundle.gz");
    nothing_installed("not enough memory to unpack");
    CHECK(exists(CARD_INBOX "/zones.bundle.gz"));
    finish();
}

TEST(from_a_file_that_is_not_a_bundle_installs_nothing) {
    start();
    write_file(CARD_INBOX "/notes.txt", "my notes\n", 9);
    tz("install --from " CARD_INBOX "/notes.txt");
    nothing_installed("what came isn't a zone bundle");
    CHECK(exists(CARD_INBOX "/notes.txt"));
    finish();
}

// --- the check and commit in steps (#1033) -------------------------------------------------------

// Each look at the clock half a step's time: a step reads twice TZZONE_SCAN_LINES lines (16) and
// stops, so the 598 zones take about 19 steps; none reads the bundle whole.
TEST(the_check_reads_a_bounded_number_of_lines_per_step) {
    start();
    clock_tick = 10000;                                 // half of tzzone.c's TZZONE_STEP_US
    write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_INBOX "/zones.bundle");
    CHECK(installed());
    CHECK(steps_run >= 598 / 32);
    CHECK_EQ(failed_calls, 0);
    finish();
    start();                                            // the download's check too
    clock_tick = 10000;
    answer_chunk = GZ_CAP;
    tz("install");
    CHECK(installed());
    CHECK(steps_run >= 598 / 32);
    finish();
}

// The largest bundle allowed, 64 KB of zones, installs from a plain file, in steps.
TEST(a_64_kb_bundle_installs_in_steps) {
    start();
    char *big = malloc(SIZE_CAP + 1);
    size_t n = (size_t)snprintf(big, SIZE_CAP, "# tzdata 2099z: synthetic\n");
    unsigned zones = 0;
    for (;;) {
        char line[96];
        int k = snprintf(line, sizeof(line), "Test/Zone_%05u CET-1CEST,M3.5.0,M10.5.0/3\n", zones);
        if (n + (size_t)k > SIZE_CAP)
            break;
        memcpy(big + n, line, (size_t)k);
        n += (size_t)k;
        zones++;
    }
    write_file(CARD_INBOX "/big.bundle", big, n);
    tz("install --from " CARD_INBOX "/big.bundle");
    char want[96];
    snprintf(want, sizeof(want), "tzdata 2099z, %u zones, in " TZZONE_BUNDLE "\n", zones);
    CHECK(strstr(out, want) != NULL);
    FILINFO fi;
    CHECK(f_stat(TZZONE_BUNDLE, &fi) == FR_OK && fi.fsize == n);
    CHECK(steps_run > 3);
    CHECK_EQ(failed_calls, 0);
    finish();
    free(big);
}

// Ctrl-C at every step of an install: before the commit nothing is installed and the file given
// is kept; after it the new bundle is whole. Never anything left staged (finish() checks).
static void ctrl_c_at_every_step(bool from) {
    start();
    if (from)
        write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    clock_tick = 10000;
    answer_chunk = 2048;
    tz(from ? "install --from " CARD_INBOX "/zones.bundle" : "install");
    int total = steps_run;
    CHECK(installed() && total > 10);
    finish();
    int installs = 0;
    for (int k = 1; k <= total; k++) {
        start();
        if (from)
            write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
        clock_tick = 10000;
        answer_chunk = 2048;
        cancel_at = k;
        tz(from ? "install --from " CARD_INBOX "/zones.bundle" : "install");
        bool in = exists(TZZONE_BUNDLE);
        CHECK(!in || installed());                      // never part of one
        if (from)
            CHECK(exists(CARD_INBOX "/zones.bundle") || installed());
        installs += in;
        finish();
    }
    CHECK_EQ(installs, 1);              // only a cut at the last step (the report), after the commit
}

// A read error part way through the check ends it early (f_gets() returns NULL as at the end):
// it must not count as the whole file checked. Nothing installed, nothing left staged.
static int fail_reads_at;
static void fail_reads(int step) {
    if (step == fail_reads_at)
        fsck_disk_reads_left = 0;
}

TEST(a_read_error_during_the_check_installs_nothing) {
    for (int from = 0; from < 2; from++) {
        start();
        clock_tick = 10000;
        answer_chunk = 2048;
        if (from)
            write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
        tz(from ? "install --from " CARD_INBOX "/zones.bundle" : "install");
        int total = steps_run;
        finish();
        start();
        clock_tick = 10000;
        answer_chunk = 2048;
        if (from)
            write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
        fail_reads_at = total - 8;                      // inside the scan: it ends 3 steps early
        before_step = fail_reads;
        tz(from ? "install --from " CARD_INBOX "/zones.bundle" : "install");
        nothing_installed("reading the staged bundle: FatFs error 1; the card's is unchanged");
        if (from)
            CHECK(exists(CARD_INBOX "/zones.bundle"));
        finish();
    }
}

// The commit refused (the card's bundle open elsewhere: another shell's `timectl zone list` holds
// it): said, the card's bundle as it was, nothing staged.
TEST(a_refused_commit_installs_nothing) {
    start();
    files_make_dirs(&FS_SYSTEM, TZZONE_DIR, true);
    write_file(TZZONE_BUNDLE, "old\n", 4);
    FIL busy;
    CHECK(f_open(&busy, TZZONE_BUNDLE, FA_READ) == FR_OK);
    write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_INBOX "/zones.bundle");
    char want[64];
    snprintf(want, sizeof(want), TZZONE_BUNDLE ": FatFs error %d", FR_LOCKED);
    CHECK(strstr(out, want) != NULL);
    CHECK_EQ(failed_calls, 1);
    CHECK(strstr(out, "zones, in") == NULL);
    f_close(&busy);
    FILINFO fi;
    CHECK(f_stat(TZZONE_BUNDLE, &fi) == FR_OK && fi.fsize == 4);
    CHECK(exists(CARD_INBOX "/zones.bundle"));
    finish();
}

TEST(ctrl_c_at_every_step_installs_all_or_nothing) {
    ctrl_c_at_every_step(true);
    ctrl_c_at_every_step(false);
}

// What the new bundle means for the saved zone: the same words as before the steps.
static const char *madrid = "CET-1CEST,M3.5.0,M10.5.0/3";

static void install_with_saved(const char *name, const char *rule) {
    start();
    snprintf(config.tz_name, sizeof(config.tz_name), "%s", name);
    snprintf(config.tz_rule, sizeof(config.tz_rule), "%s", rule);
    write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_INBOX "/zones.bundle");
    CHECK(installed());
    CHECK(strstr(out, "timectl zone install: tzdata 2026f, 598 zones, in " TZZONE_BUNDLE "\n") !=
          NULL);
}

static void set_zone_at_step_3(int step) {
    if (step == 3)
        snprintf(config.tz_name, sizeof(config.tz_name), "Europe/Paris");
}

TEST(the_report_on_the_saved_zone) {
    install_with_saved("", "");
    CHECK(strstr(out, "'timectl zone list' lists them, 'timectl zone <name>' sets one\n") != NULL);
    finish();
    install_with_saved("Europe/Madrid", madrid);
    CHECK(strstr(out, "the rule for Europe/Madrid is unchanged\n") != NULL);
    finish();
    install_with_saved("europe/madrid", madrid);         // as saved: the bundle's match ignores case
    CHECK(strstr(out, "the rule for europe/madrid is unchanged\n") != NULL);
    finish();
    install_with_saved("Europe/Madrid", "CET-1");
    CHECK(strstr(out, "the rule for Europe/Madrid is now CET-1CEST,M3.5.0,M10.5.0/3 (saved: "
                      "CET-1); 'timectl zone Europe/Madrid' on the console takes it\n") != NULL);
    finish();
    install_with_saved("Nowhere/Land", "UTC0");
    CHECK(strstr(out, "it has no zone Nowhere/Land; the saved rule stays in use\n") != NULL);
    finish();
    // Set while the install runs: not compared against the zone looked up.
    start();
    snprintf(config.tz_name, sizeof(config.tz_name), "Europe/Madrid");
    snprintf(config.tz_rule, sizeof(config.tz_rule), "%s", madrid);
    clock_tick = 10000;
    before_step = set_zone_at_step_3;
    write_file(CARD_INBOX "/zones.bundle", bundle.data, bundle.len);
    tz("install --from " CARD_INBOX "/zones.bundle");
    CHECK(installed());
    CHECK(strstr(out, "the zone was changed during the install; 'timectl zone' shows it\n") != NULL);
    CHECK(strstr(out, "unchanged") == NULL);
    finish();
}

TEST_MAIN(
    bundle = read_host(TZ_BUNDLE);
    bundle_gz = read_host(TZ_BUNDLE_GZ);
    RUN(the_download_is_the_commits_gzipped_bundle);
    RUN(a_download_with_another_hash_installs_nothing);
    RUN(a_download_past_the_cap_stops);
    RUN(a_download_that_is_not_a_gzipped_bundle_installs_nothing);
    RUN(a_download_that_inflates_past_the_cap_installs_nothing);
    RUN(too_little_heap_installs_nothing);
    RUN(a_404_says_how_else);
    RUN(a_build_that_is_not_a_commit_downloads_nothing);
    RUN(ctrl_c_during_the_download_installs_nothing);
    RUN(an_install_replaces_the_cards_bundle);
    RUN(from_a_plain_or_gzipped_file);
    RUN(from_a_file_read_and_removed_as_the_consoles);
    RUN(from_the_root_a_colon_or_a_directory_is_refused);
    RUN(lines_are_read_as_f_gets_read_them);
    RUN(from_a_bad_gzipped_file_installs_nothing_and_keeps_it);
    RUN(from_a_file_that_is_not_a_bundle_installs_nothing);
    RUN(the_check_reads_a_bounded_number_of_lines_per_step);
    RUN(a_64_kb_bundle_installs_in_steps);
    RUN(ctrl_c_at_every_step_installs_all_or_nothing);
    RUN(a_read_error_during_the_check_installs_nothing);
    RUN(a_refused_commit_installs_nothing);
    RUN(the_report_on_the_saved_zone);
    free(bundle.data);
    free(bundle_gz.data);
)
