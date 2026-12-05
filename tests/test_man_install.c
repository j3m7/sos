// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `man install` (src/man/man.c) on real FatFs, with a scripted HTTP client in place of
// src/net/http.c (#498): the bundle comes from the firmware's own commit and nothing else (no
// second request to main on a 404, none at all for a build that isn't a commit); a download past
// MAN_BUNDLE_MAX stops with no page from it in /sys/man (F177); a --from file that holds no page
// is kept (F176); a complete install keeps its bundle as /sys/man.bundle and counts the pages the
// bundle didn't have, removing them only for --clean on the console after 'yes' (#747, #979);
// user pages in /var/man are found and listed, never touched. src/core/repo_url.c builds the URL.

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

// A job is stopped (Ctrl-C) at its step cancel_at (0: never), and the card changes from the
// card_change_at'th files_card_changed() call on (0: never).
static int cancel_at, card_change_at, card_checks;

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 1; step(sh, arg, cancel_at && steps >= cancel_at); steps++)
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

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn fn, void *arg) {
    (void)sh, (void)secret;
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

const char *files_error(int fr) {
    static char text[32];
    snprintf(text, sizeof(text), "FatFs error %d", fr);
    return text;
}
files_hold_t files_hold(void) { return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; }
bool files_card_changed(files_hold_t hold) {
    (void)hold;
    return card_change_at && ++card_checks >= card_change_at;
}
bool files_write_allowed(const shell_t *sh, const char *path) { (void)sh, (void)path; return true; }
static char shown[256];                 // the page edit_view_file() was given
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
    (void)sh, (void)name;
    snprintf(shown, sizeof(shown), "%s", path);
}

// The kept copy's writes (man.c's weak man_kept_write()): the kept_writes_ok'th and later fail
// (-1: none fail).
static int kept_writes_ok = -1, kept_writes;

FRESULT man_kept_write(FIL *f, const void *buf, UINT n, UINT *wrote) {
    if (kept_writes_ok >= 0 && kept_writes++ >= kept_writes_ok) {
        *wrote = 0;
        return FR_DISK_ERR;
    }
    return f_write(f, buf, n, wrote);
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
    cancel_at = card_change_at = card_checks = 0;
    kept_writes_ok = -1;
    kept_writes = 0;
    ask_prompt = NULL;
    ask_fn = NULL;
    ask_arg = NULL;
    asks = 0;
    shown[0] = '\0';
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
// --from is kept too now (#979).
TEST(from_a_file_that_is_not_a_bundle) {
    start();
    write_file(CARD_INBOX "/notes.txt", "my notes\nnothing like a page\n");
    man("install --from " CARD_INBOX "/notes.txt");
    CHECK(strstr(out, "0 pages installed") != NULL);
    CHECK(strstr(out, "not a page bundle") != NULL);
    CHECK(exists(CARD_INBOX "/notes.txt"));
    CHECK(!exists(CARD_MAN_BUNDLE));                    // no page: nothing kept
    write_file(CARD_INBOX "/man.bundle", bundle);
    man("install --from " CARD_INBOX "/man.bundle");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(exists(CARD_INBOX "/man.bundle"));            // the source stays (#979)
    CHECK_EQ(http_starts, 0);
    finish();
}

static const shell_io_t io_ssh = {.name = "ssh", .admin = false};

static void answer(const char *text) {
    out_len = 0;
    out[0] = '\0';
    shell_answer_fn fn = ask_fn;
    ask_fn = NULL;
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
    FIL f;
    UINT got = 0;
    if (f_open(&f, path, FA_READ) == FR_OK) {
        f_read(&f, text, sizeof(text) - 1, &got);
        f_close(&f);
    }
    text[got] = '\0';
    return text;
}

// Old pages in /sys/man: two the bundle doesn't have, and things that aren't pages; and a user
// page in /var/man.
static void old_pages(void) {
    files_make_dirs(CARD_MAN_DIR, true);
    write_file(CARD_MAN_DIR "/zz-old.txt", "NAME\n    zz-old - gone\n");
    write_file(CARD_MAN_DIR "/renamed.txt", "NAME\n    renamed - gone\n");
    write_file(CARD_MAN_DIR "/notes.md", "mine\n");                  // not *.txt
    write_file(CARD_MAN_DIR "/my notes.txt", "mine\n");              // not a topic
    f_mkdir(CARD_MAN_DIR "/sub.txt");                                 // a directory
    write_file(CARD_MAN_DIR "/LS.txt", "old ls\n");                  // the bundle's, any case
    files_make_dirs(CARD_USER_MAN, true);
    write_file(CARD_USER_MAN "/mine.txt", "NAME\n    mine - my own page\n");
}

static bool others_kept(void) {
    return exists(CARD_MAN_DIR "/notes.md") && exists(CARD_MAN_DIR "/my notes.txt") &&
           exists(CARD_MAN_DIR "/sub.txt") && exists(CARD_USER_MAN "/mine.txt");
}

static bool old_kept(void) {
    return exists(CARD_MAN_DIR "/zz-old.txt") && exists(CARD_MAN_DIR "/renamed.txt");
}

static void serve(const char *body) {
    answer_body = body;
    answer_len = strlen(body);
}

// #979: a complete install keeps its bundle as /sys/man.bundle, from GitHub and --from alike;
// --from the kept copy reinstalls and keeps it; a partial install leaves the kept one alone.
TEST(an_install_keeps_the_bundle) {
    start();
    serve(bundle);
    man("install");
    CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), bundle));
    static const char other[] = "@@ ls\nNAME\n    ls - other\n";
    write_file(CARD_INBOX "/man.bundle", other);
    man("install --from " CARD_INBOX "/man.bundle");
    CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), other));
    CHECK(exists(CARD_INBOX "/man.bundle"));
    man("install --from " CARD_MAN_BUNDLE);
    CHECK(strstr(out, "1 page installed") != NULL);
    CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), other));
    CHECK_EQ(failed_calls, 0);
    size_t big = 600 * 1024;                            // past the cap: nothing kept
    char *body = malloc(big);
    CHECK(body != NULL);
    memcpy(body, bundle, sizeof(bundle) - 1);
    memset(body + sizeof(bundle) - 1, 'x', big - (sizeof(bundle) - 1));
    answer_body = body;
    answer_len = big;
    man("install");
    CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), other));
    free(body);
    static const char skips[] = "@@ ls\nNAME\n    ls\n@@ Not/A-topic\ntext\n";
    serve(skips);                                       // a page skipped: nothing kept
    man("install");
    CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), other));
    finish();
}

// The kept copy's write fails partway through the bundle: the copy is dropped (an older kept
// bundle stays as it was), every page still installs, and the old pages are still counted, from
// the topics installed rather than the kept file.
TEST(a_failed_kept_copy_doesnt_stop_the_install) {
    size_t big = 4 * 1024;                              // several chunks of the download
    char *body = malloc(big + sizeof(bundle));
    CHECK(body != NULL);
    memcpy(body, "@@ long\n", 8);
    memset(body + 8, 'x', big - 8);
    body[big - 1] = '\n';
    memcpy(body + big, bundle, sizeof(bundle));         // ls and cat after it, NUL-ended
    for (int had = 0; had < 2; had++) {
        start();
        old_pages();
        if (had)
            write_file(CARD_MAN_BUNDLE, "older\n");
        serve(body);
        kept_writes_ok = 1;                             // the second chunk's write fails
        man("install");
        CHECK(strstr(out, "writing " CARD_MAN_BUNDLE ": ") != NULL);
        CHECK(strstr(out, "(the bundle won't be kept)") != NULL);
        CHECK(strstr(out, "3 pages installed") != NULL);
        CHECK(exists(CARD_MAN_DIR "/long.txt") && exists(CARD_MAN_DIR "/ls.txt") &&
              exists(CARD_MAN_DIR "/cat.txt"));
        CHECK(!strcmp(file_text(CARD_MAN_BUNDLE), had ? "older\n" : ""));
        CHECK(strstr(out, "2 pages in " CARD_MAN_DIR " not in this bundle") != NULL);
        CHECK(old_kept() && others_kept());
        CHECK_EQ(failed_calls, 0);
        finish();
    }
    free(body);
}

// A plain install removes nothing and counts the pages the bundle didn't have; with none, says
// nothing about them.
TEST(a_plain_install_removes_nothing) {
    start();
    old_pages();
    serve(bundle);
    man("install");
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(strstr(out, "man install: 2 pages in " CARD_MAN_DIR " not in this bundle: "
                      "'man install --clean' removes them\n") != NULL);
    CHECK(old_kept() && others_kept());
    CHECK_EQ(asks, 0);
    CHECK_EQ(failed_calls, 0);
    f_unlink(CARD_MAN_DIR "/zz-old.txt");
    f_unlink(CARD_MAN_DIR "/renamed.txt");
    man("install");
    CHECK(strstr(out, "not in this bundle") == NULL);
    finish();
}

// --clean lists the old pages and asks: anything but 'yes' (or Ctrl-C) removes none; 'yes'
// removes exactly those, from GitHub and --from (either order) alike.
TEST(clean_asks_then_removes_the_listed_pages) {
    static const char *const ways[] = {"install --clean",
                                       "install --clean --from " CARD_INBOX "/man.bundle",
                                       "install --from " CARD_INBOX "/man.bundle --clean"};
    for (int w = 0; w < 3; w++) {
        start();
        old_pages();
        serve(bundle);
        write_file(CARD_INBOX "/man.bundle", bundle);
        man(ways[w]);
        CHECK(strstr(out, "2 pages installed") != NULL);
        CHECK(strstr(out, "pages in " CARD_MAN_DIR " not in this bundle:\n") != NULL);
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
        CHECK_EQ(failed_calls, 0);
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
    serve(bundle);
    man("install --clean");
    shell_answer_fn first_fn = ask_fn;
    void *first_arg = ask_arg;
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

// From SSH, --clean installs without the clean part: no question, nothing removed, and the
// count says the console removes them.
TEST(clean_from_ssh_installs_without_it) {
    start();
    old_pages();
    sh.io = &io_ssh;
    serve(bundle);
    man("install --clean");
    CHECK(strstr(out, "--clean is console only: installing without it") != NULL);
    CHECK(strstr(out, "2 pages installed") != NULL);
    CHECK(strstr(out, "'man install --clean' on the console removes them") != NULL);
    CHECK_EQ(asks, 0);
    CHECK(old_kept() && others_kept());
    finish();
}

// A partial install neither counts nor asks: past the cap, a skipped page, a file that isn't a
// bundle, a 404.
TEST(a_partial_install_never_cleans) {
    start();
    old_pages();
    size_t big = 600 * 1024;                            // past the cap: stopped
    char *body = malloc(big);
    CHECK(body != NULL);
    memcpy(body, bundle, sizeof(bundle) - 1);
    memset(body + sizeof(bundle) - 1, 'x', big - (sizeof(bundle) - 1));
    answer_body = body;
    answer_len = big;
    man("install --clean");
    CHECK(strstr(out, "not a page bundle") != NULL);
    free(body);
    static const char skips[] = "@@ ls\nNAME\n    ls\n@@ Not/A-topic\ntext\n@@ cat\nNAME\n";
    serve(skips);                                       // a page skipped
    man("install --clean");
    CHECK(strstr(out, "2 pages installed in " CARD_MAN_DIR " (some skipped") != NULL);
    CHECK(strstr(out, "not complete: no old pages looked for") != NULL);
    CHECK(strstr(out, "not in this bundle") == NULL);
    write_file(CARD_INBOX "/notes.txt", "my notes\n");  // not a bundle
    man("install --clean --from " CARD_INBOX "/notes.txt");
    CHECK(strstr(out, "not a page bundle") != NULL);
    answer_status = 404;
    man("install --clean");
    CHECK_EQ(asks, 0);
    CHECK(old_kept() && others_kept());
    finish();
}

// More old pages than one question lists: the first MAN_CLEAN_MAX (64), "... and N more"; 'yes'
// removes those only, and the next --clean the rest.
TEST(many_old_pages_over_two_questions) {
    start();
    files_make_dirs(CARD_MAN_DIR, true);
    char path[64];
    for (int i = 0; i < 70; i++) {
        snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
        write_file(path, "x\n");
    }
    serve(bundle);
    man("install");
    CHECK(strstr(out, "70 pages in " CARD_MAN_DIR " not in this bundle") != NULL);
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

// Ctrl-C or a card change while the bundle comes in: no count, no question. During the removal
// after 'yes': it stops there, with what went named and the rest left for the next --clean.
TEST(a_stop_or_card_change_stops_the_clean) {
    size_t big = 60 * 1024;                             // three steps' worth of download
    char *body = malloc(big + sizeof(bundle));
    CHECK(body != NULL);
    memcpy(body, bundle, sizeof(bundle) - 1);
    memcpy(body + sizeof(bundle) - 1, "@@ long\n", 8);
    memset(body + sizeof(bundle) - 1 + 8, 'x', big - 8);
    body[sizeof(bundle) - 1 + big - 1] = '\n';
    for (int how = 0; how < 2; how++) {
        start();
        old_pages();
        answer_body = body;
        answer_len = sizeof(bundle) - 1 + big;
        if (how)
            card_change_at = 2;                         // the download's second step
        else
            cancel_at = 2;
        man("install --clean");
        CHECK(strstr(out, "pages installed") == NULL);
        CHECK(!exists(CARD_MAN_DIR "/long.txt"));
        CHECK(strstr(out, "not in this bundle") == NULL);
        CHECK_EQ(asks, 0);
        CHECK(old_kept());
        CHECK_EQ(failed_calls, how);                    // Ctrl-C isn't a failure
        finish();
    }
    free(body);
    char path[64];
    for (int how = 0; how < 2; how++) {
        start();
        files_make_dirs(CARD_MAN_DIR, true);
        for (int i = 0; i < 60; i++) {
            snprintf(path, sizeof(path), CARD_MAN_DIR "/old-page-%02d.txt", i);
            write_file(path, "x\n");
        }
        serve(bundle);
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

// The user's pages in /var/man: `man <topic>` finds one there, /sys/man wins on a name both
// have, and the list shows both, the user's under a heading of their own.
TEST(user_pages_in_var_man) {
    start();
    files_make_dirs(CARD_USER_MAN, true);
    write_file(CARD_USER_MAN "/mine.txt", "NAME\n    mine - my own page\n");
    man("mine");                                        // only user pages: still found
    CHECK(!strcmp(shown, CARD_USER_MAN "/mine.txt"));
    man("");
    CHECK(strstr(out, "local pages (" CARD_USER_MAN "):\n  mine") != NULL);
    serve(bundle);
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

TEST_MAIN(
    RUN(the_url_is_the_firmwares_commit);
    RUN(install_from_the_commit);
    RUN(a_404_tries_nothing_else);
    RUN(a_dirty_build_asks_nothing);
    RUN(a_download_past_the_cap_stops);
    RUN(from_a_file_that_is_not_a_bundle);
    RUN(an_install_keeps_the_bundle);
    RUN(a_failed_kept_copy_doesnt_stop_the_install);
    RUN(a_plain_install_removes_nothing);
    RUN(clean_asks_then_removes_the_listed_pages);
    RUN(clean_answers_only_its_own_question_on_its_card);
    RUN(clean_from_ssh_installs_without_it);
    RUN(a_partial_install_never_cleans);
    RUN(many_old_pages_over_two_questions);
    RUN(a_stop_or_card_change_stops_the_clean);
    RUN(user_pages_in_var_man);
)
