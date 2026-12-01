// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `man install` (src/man/man.c) on real FatFs, with a scripted HTTP client in place of
// src/net/http.c (#498): the bundle comes from the firmware's own commit and nothing else (no
// second request to main on a 404, none at all for a build that isn't a commit); a download past
// MAN_BUNDLE_MAX stops with no page from it in /sys/man (F177); a --from file that holds no page
// is kept (F176). src/core/repo_url.c builds the URL.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/repo_url.h"
#include "core/version.h"
#include "edit/edit.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "man/man.h"
#include "net/http.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "fsck_disk.h"
#include "test.h"

// --- the firmware's version (core/version.h) ----------------------------------------------------

static char version[32] = "0123456789ab";
const char *const sos_version = version;

// --- what man.c uses besides FatFs ----------------------------------------------------------------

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

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    shell_write(sh, buf, len);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *sh) { (void)sh; return 4096; }

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 1; step(sh, arg, false); steps++)
        if (steps >= 100000) {
            CHECK(!"the job never ended");
            return;
        }
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn fn, void *arg) {
    (void)sh, (void)prompt, (void)secret, (void)fn, (void)arg;
}

complete_dir_t shell_list_dir(shell_t *sh, const char *dir, complete_entry_fn fn, void *arg) {
    (void)sh, (void)dir, (void)fn, (void)arg;
    return (complete_dir_t)0;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

const char *files_error(int fr) {
    static char text[32];
    snprintf(text, sizeof(text), "FatFs error %d", fr);
    return text;
}
files_hold_t files_hold(void) { return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; }
bool files_card_changed(files_hold_t hold) { (void)hold; return false; }
bool files_write_allowed(const shell_t *sh, const char *path) { (void)sh, (void)path; return true; }
void files_cat(shell_t *sh, const char *who, const char *arg) { (void)sh, (void)who, (void)arg; }

int files_make_dirs(const char *path, bool self) {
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
    return FR_OK;
}

void edit_view_file(shell_t *sh, const char *path, const char *name) {
    (void)sh, (void)path, (void)name;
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
static const char *answer_body = "";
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
    memcpy(buf, answer_body + r->pos, n);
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

#define SECTORS (1u << 18)

static const shell_io_t io_console = {.name = "console", .admin = true};
static shell_t sh;
static fsck_disk_t *disk;

static void start(void) {
    disk = fsck_disk_format(SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    files_make_dirs(CARD_INBOX, true);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    http_starts = 0;
    last_url[0] = '\0';
    answer_status = 200;
    answer_body = "";
    answer_len = 0;
    snprintf(version, sizeof(version), "0123456789ab");
}

static void finish(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static void man(const char *args) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", args);
    out_len = 0;
    out[0] = '\0';
    man_command(&sh, buf);
}

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

static void write_file(const char *path, const char *text) {
    FIL f;
    UINT w;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, text, (UINT)strlen(text), &w) == FR_OK);
    f_close(&f);
}

static const char bundle[] = "@@ ls\nNAME\n    ls - list a directory\n@@ cat\nNAME\n    cat - print\n";

// --- tests ---------------------------------------------------------------------------------------

TEST(the_url_is_the_firmwares_commit) {
    char url[128];
    CHECK(repo_url("0123456789ab", "man/pages.bundle", url, sizeof(url)));
    CHECK(!strcmp(url, "https://raw.githubusercontent.com/j3m7/sos/0123456789ab/man/pages.bundle"));
    CHECK(repo_url("0123456789ab", "tz/zones.bundle", url, sizeof(url)));
    CHECK(!strcmp(url, "https://raw.githubusercontent.com/j3m7/sos/0123456789ab/tz/zones.bundle"));
    CHECK(!repo_url("0123456789ab-dirty", "man/pages.bundle", url, sizeof(url)) && !url[0]);
    CHECK(!repo_url("main", "man/pages.bundle", url, sizeof(url)));
    CHECK(!repo_url("0123456789ag", "man/pages.bundle", url, sizeof(url)));  // not hex
    CHECK(!repo_url("0123456789ab", "man/pages.bundle", url, 20) && !url[0]);  // too long
}

TEST(install_from_the_commit) {
    start();
    answer_body = bundle;
    answer_len = strlen(bundle);
    man("install");
    CHECK_EQ(http_starts, 1);
    CHECK(strstr(last_url, "/0123456789ab/man/pages.bundle") != NULL);
    CHECK(exists(CARD_MAN_DIR "/ls.txt") && exists(CARD_MAN_DIR "/cat.txt"));
    CHECK(strstr(out, "2 pages installed") != NULL);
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
    CHECK(strstr(out, "'man install --from " CARD_INBOX "/man.bundle' on the console installs it\n")
          != NULL);                                     // the whole hint, not cut
    CHECK(!exists(CARD_MAN_DIR));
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
    CHECK(strstr(out, "on the console installs it\n") != NULL);
    CHECK_EQ(failed_calls, 1);
    finish();
}

// F177: a download past MAN_BUNDLE_MAX stops; the page it was writing doesn't reach /sys/man.
TEST(a_download_past_the_cap_stops) {
    start();
    size_t big = 600 * 1024;
    char *body = malloc(big);
    CHECK(body != NULL);
    memcpy(body, "@@ huge\n", 8);
    memset(body + 8, 'x', big - 8);
    answer_body = body;
    answer_len = big;
    man("install");
    CHECK(strstr(out, "over 512 KB: not a page bundle") != NULL);
    CHECK(!exists(CARD_MAN_DIR "/huge.txt"));
    CHECK_EQ(failed_calls, 1);
    free(body);
    finish();
}

// F176: --from a file with no "@@ <topic>" line: no page, and the file is kept; a real bundle
// --from is removed after.
TEST(from_a_file_that_is_not_a_bundle) {
    start();
    write_file(CARD_INBOX "/notes.txt", "my notes\nnothing like a page\n");
    man("install --from " CARD_INBOX "/notes.txt");
    CHECK(strstr(out, "0 pages installed") != NULL);
    CHECK(strstr(out, "not a page bundle") != NULL && strstr(out, "kept") != NULL);
    CHECK(exists(CARD_INBOX "/notes.txt"));
    write_file(CARD_INBOX "/man.bundle", bundle);
    man("install --from " CARD_INBOX "/man.bundle");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(strstr(out, "removed") != NULL);
    CHECK(!exists(CARD_INBOX "/man.bundle"));
    CHECK_EQ(http_starts, 0);
    finish();
}

TEST_MAIN(
    RUN(the_url_is_the_firmwares_commit);
    RUN(install_from_the_commit);
    RUN(a_404_tries_nothing_else);
    RUN(a_dirty_build_asks_nothing);
    RUN(a_download_past_the_cap_stops);
    RUN(from_a_file_that_is_not_a_bundle);
)
