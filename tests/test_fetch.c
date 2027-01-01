// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fetch.c's temporary, over the file layer in memory (src/fs/fs_mem.c): the request is a
// stand-in that answers 200 with a body of BODY bytes, BODY_PIECE at a time.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/bigjob.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/sha256hw.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "net/fetch.h"
#include "net/http.h"
#include "pico/time.h"
#include "shell/progline.h"
#include "test.h"

#define BODY       (32u << 10)
#define BODY_PIECE 1024

static char said[4096];
static void add(const char *p, size_t n) {
    size_t at = strlen(said);
    n = n < sizeof(said) - 1 - at ? n : sizeof(said) - 1 - at;
    memcpy(said + at, p, n);
    said[at + n] = '\0';
}

// --- the request --------------------------------------------------------------------------------

static size_t sent;
static const http_resp_t ok_200 = {.status = 200, .minor = 1};
http_req_t *http_start(const http_opts_t *o, const char **err) {
    (void)o, (void)err;
    sent = 0;
    return (http_req_t *)&sent;
}
http_state_t http_poll(http_req_t *r) { (void)r; return sent < BODY ? HTTP_BODY : HTTP_DONE; }
int http_read(http_req_t *r, void *buf, size_t len) {
    (void)r;
    if (sent == BODY)
        return -1;
    size_t n = len < BODY_PIECE ? len : BODY_PIECE;
    n = n < BODY - sent ? n : BODY - sent;
    memset(buf, 'n', n);
    sent += n;
    return (int)n;
}
const http_resp_t *http_response(const http_req_t *r) { (void)r; return &ok_200; }
const char *http_error(const http_req_t *r) { (void)r; return "failed"; }
const tls_stats_t *http_tls_stats(const http_req_t *r) { (void)r; return NULL; }
bool http_plain(const http_req_t *r) { (void)r; return false; }
unsigned http_redirects(const http_req_t *r) { (void)r; return 0; }
void http_root_hint(shell_t *sh, const char *command, const http_req_t *r) { (void)sh; (void)command; (void)r; }
const char *http_url(const http_req_t *r) { (void)r; return "https://h/f"; }
void http_close(http_req_t *r) { (void)r; }

// --- the shell and the machine ------------------------------------------------------------------

static uint64_t now;
uint64_t time_us_64(void) { return now += 100000; }     // every step ends after a round or two
bool loop_step_more(uint64_t t0_us, uint64_t now_us, uint64_t budget_us, unsigned rounds) {
    (void)t0_us, (void)now_us, (void)budget_us;
    return rounds < 2;
}
void shell_write(shell_t *s, const char *p, size_t n) { (void)s; add(p, n); }
void shell_ewrite(shell_t *s, const char *p, size_t n) { (void)s; add(p, n); }
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    add(line, strlen(line));
}
static int step_no, cancel_at;
static void (*at_step)(void);
static bool failed;
void shell_run_job(shell_t *s, shell_job_fn step, void *arg) {
    for (step_no = 1; step_no < 1000; step_no++) {
        if (at_step)
            at_step();
        bool stop = cancel_at && step_no >= cancel_at;
        if (!step(s, arg, stop) || stop)
            return;
    }
    CHECK(!"the job never ended");
}
void shell_job_failed(shell_t *s) { (void)s; failed = true; }
void shell_job_ready(shell_t *s) { (void)s; }
void shell_job_wait_event(shell_t *s, uint32_t events, uint64_t at) { (void)s, (void)events, (void)at; }
void shell_job_wait_room(shell_t *s, uint64_t at) { (void)s, (void)at; }
bool shell_has_terminal(shell_t *s) { (void)s; return false; }
unsigned shell_width(shell_t *s) { (void)s; return 80; }
void shell_term_ctl(shell_t *s, const char *seq) { (void)s, (void)seq; }
bool shell_errors_kept(shell_t *s) { (void)s; return false; }
bool shell_output_piped(const shell_t *s) { (void)s; return false; }
int shell_write_space(shell_t *s) { (void)s; return 4096; }
const void *shell_job_owner(shell_t *s) { return s; }
void shell_bigjob_busy(shell_t *s, const char *what, const char *other) { (void)s, (void)what, (void)other; }
const char *bigjob_try_begin(const char *name, const void *owner) { (void)name, (void)owner; return NULL; }
void bigjob_end(const void *owner) { (void)owner; }
bool sha256hw_begin(void) { return false; }
void sha256hw_update(const uint8_t *data, size_t len) { (void)data, (void)len; }
void sha256hw_finish(uint8_t out[32]) { (void)out; }
void sha256hw_abort(void) {}

// --- files.c's, as it does them (tests/test_files.c tests the real ones) ------------------------

const fs_cred_t *files_cred(const shell_t *sh) { (void)sh; return &FS_ROOT; }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
files_hold_t files_hold(void) { return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; }
bool files_card_changed(files_hold_t hold) { (void)hold; return false; }
void files_note_change(shell_t *sh, const char *path) { (void)sh, (void)path; }
void files_part_exists(shell_t *sh, const char *cmd, const char *part) {
    shell_eprintf(sh, "%s: %s: exists (move or remove it)\n", cmd, part);
}
fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at) { (void)f, (void)synced_at; return FS_OK; }
fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made) {
    fs_err_t e = fs_open(f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    return e == FS_OK ? fs_file_id(f, made) : e;
}
static bool is_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK && st.id.ino == made->ino && st.id.gen == made->gen;
}
bool files_remove_made(shell_t *sh, const char *cmd, const fs_cred_t *who, const char *path,
                       const fs_id_t *made) {
    if (is_made(who, path, made)) {
        fs_remove(who, path);
        return true;
    }
    fs_stat_t st;
    if (fs_stat(who, path, &st) == FS_NOENT)
        shell_eprintf(sh, "%s: %s: the temporary file is gone\n", cmd, path);
    else
        shell_eprintf(sh, "%s: %s is left: another file is in the temporary file's place\n", cmd,
                      path);
    return false;
}
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what, const char *part,
                                   const fs_id_t *made, const char *dest, bool replace,
                                   unsigned fresh, const char **why) {
    (void)sh, (void)cmd, (void)what, (void)replace, (void)fresh;
    if (!is_made(&FS_ROOT, part, made)) {
        *why = "another file is in the temporary file's place";
        return FILES_NOT_INSTALLED;
    }
    fs_err_t err = fs_rename(&FS_ROOT, part, dest, 0);
    *why = fs_strerror(err);
    return err == FS_OK ? FILES_INSTALLED : FILES_NOT_INSTALLED;
}

// --- the tests ----------------------------------------------------------------------------------

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_ROOT, path, &st) == FS_OK;
}

static bool moved;
static void move_dirs(void) {
    if (moved || !there("/in/f.part"))
        return;
    moved = true;
    CHECK_EQ(fs_rename(&FS_ROOT, "/in", "/old", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/stash", "/in", 0), FS_OK);
}

static void run(void) {
    static shell_t sh = {.cwd = "/"};
    static char a0[] = "fetch", a1[] = "https://h/f", a2[] = "/in/f";
    char *argv[] = {a0, a1, a2, NULL};
    said[0] = '\0';
    failed = false;
    fetch_command(&sh, 3, argv);
}

static void setup(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/in"), FS_OK);
}

TEST(a_download_is_installed) {
    setup();
    cancel_at = 0;
    run();
    CHECK(!failed && there("/in/f") && !there("/in/f.part"));
}

// Another directory, with a file of the temporary's name, takes the directory's place: the file
// stays, whether the download ends or is stopped.
TEST(another_file_in_the_temporarys_place_is_left) {
    for (int stop = 0; stop < 2; stop++) {
        setup();
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/stash"), FS_OK);
        CHECK_EQ(fs_mem_put("/stash/f.part", "theirs", 6), FS_OK);
        moved = false;
        at_step = move_dirs;
        cancel_at = stop ? 4 : 0;
        run();
        at_step = NULL;
        uint8_t got[8];
        size_t n = 0;
        CHECK(moved && failed == !stop);      // a stopped one is no failure
        CHECK_EQ(fs_mem_get("/in/f.part", got, sizeof(got), &n), FS_OK);
        CHECK(n == 6 && !memcmp(got, "theirs", 6));
        CHECK(!there("/in/f"));
        CHECK(strstr(said, "fetch: /in/f.part is left: another file is in") != NULL);
    }
}

TEST_MAIN(RUN(a_download_is_installed); RUN(another_file_in_the_temporarys_place_is_left);
          fs_mem_reset();)
