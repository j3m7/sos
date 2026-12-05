// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The manual pages: plain text files on the card, /sys/man/<topic>.txt, one per command, written in
// the repository (man/) and copied to the card either over SFTP (tools/man-install.sh) or by
// `man install`, which downloads them from GitHub over HTTPS. The firmware holds no page.
//
// `man <topic>` shows a page in the pager (edit_view_file: the file is read as you move, so a
// page can't send the terminal a sequence). When the output is piped (`man wifi | head 12`) it
// prints the page as `cat` does instead (files_cat, a job). `man` alone lists the pages: a job
// (shell/shell.h) that reads the directory, sorts the names and prints each page's one-line
// description from its NAME section, a few pages per pass. Without any pages, both offer to
// download them. The user's own pages live in /var/man (#979): `man <topic>` looks there after
// /sys/man, the list shows them in a section of their own, and no install touches them.
//
// `man install` fetches one file, man/pages.bundle, built from the repository's pages by
// tools/man-bundle.sh: a line "@@ <topic>" starts each page. It is taken from the commit the
// firmware was built from, so the pages match the running firmware, or from main if the build
// isn't a pushed commit (or the commit has no pages yet). Each page is staged in /sys/tmp and
// moved into place when it is complete (files/stage.h), so a download that fails midway leaves
// the pages before it whole and drops the one it was on, and a power cut leaves each page old or
// new; /sys/man is made at the first page, so a download that fails before any leaves nothing.
// An install that completed with no page skipped keeps the bundle as /sys/man.bundle and counts
// the pages in /sys/man the bundle didn't have (a command removed or renamed since, #747). It
// removes none (#979): `man install --clean`, on the console, lists them and removes them once
// the answer is 'yes'. A partial install neither keeps the bundle nor counts or removes anything.

#include "man/man.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "ff.h"

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "core/repo_url.h"
#include "core/version.h"
#include "edit/edit.h"
#include "files/files.h"
#include "files/path.h"
#include "files/stage.h"
#include "files/sdcard.h"
#include "man/man_topic.h"
#if SOS_HAVE_HTTP
#include "net/http.h"
#endif
#include "shell/complete.h"
#include "shell/termtext.h"

#define MAN_DIR         CARD_MAN_DIR
#define MAN_USER_DIR    CARD_USER_MAN   // the user's own pages (#979)
#define MAN_KEPT        CARD_MAN_BUNDLE // the last complete install's bundle (#979)
#define MAN_PAGES_MAX   128             // pages the listing can sort (both directories)
#define MAN_HEAD_BYTES  256             // the start of a page: NAME and its description line
#define MAN_DESC_MAX    64              // description shown in the listing
// A listing line: 2 spaces, the name, a space, the description (the filter may grow it by a
// few bytes), CRLF.
#define MAN_LIST_LINE   (MAN_TOPIC_MAX + MAN_DESC_MAX + 16)
#define MAN_PER_PASS    4               // pages opened per job step
#define MAN_BUNDLE_PATH "man/pages.bundle"       // in the repository (core/repo_url.h)
#define MAN_BUNDLE_MAX  (512u * 1024)           // a download larger isn't a page bundle (~143 KB)
#define MAN_STEP_US     20000           // most of a main-loop pass the install job takes
#define MAN_KEEP_MAX    192             // topics an install remembers (75 pages today)
#define MAN_GONE_TEXT   160             // the names `removed N old pages:` lists
#define MAN_CLEAN_MAX   64              // pages one `man install --clean` question lists

#define MAN_FROM_INBOX                                                                         \
    "tools/man-install.sh <host> puts the bundle on the card from the repository, then\n"     \
    "'man install --from " CARD_INBOX "/man.bundle' on the console installs it\n"
#if SOS_HAVE_HTTP
#define MAN_HOW_TO_INSTALL                                                                     \
    "no manual pages on the card: 'man install' downloads them from GitHub (the board needs\n" \
    "the network); or " MAN_FROM_INBOX
#else
#define MAN_HOW_TO_INSTALL                                                                     \
    "no manual pages on the card (this image has no HTTP client for 'man install'):\n"        \
    MAN_FROM_INBOX
#endif


static void page_path(char *out, size_t cap, const char *dir, const char *topic) {
    snprintf(out, cap, "%s/%s" MAN_EXT, dir, topic);
}

// Is there at least one page in `dir`? (A /sys/man left empty by a failed download counts as no
// pages, so the offer to download comes again.)
static bool have_pages(const char *dir) {
    DIR d;
    if (f_opendir(&d, dir) != FR_OK)
        return false;
    FILINFO fi;
    bool found = false;
    char topic[MAN_TOPIC_MAX + 1];
    while (!found && f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        found = !(fi.fattrib & AM_DIR) && man_topic_of(fi.fname, topic, sizeof(topic));
    f_closedir(&d);
    return found;
}

// --- installing ----------------------------------------------------------------------------------
//
// The bundle comes from GitHub (`man install`, any shell: a fixed source, the firmware's own
// commit and nothing else, #498) or from a file on the card (`man install --from <file>`, console only: the only shell
// that may name the source of a /sys file; docs/design/fs-layout.md §3.1).

typedef struct {
#if SOS_HAVE_HTTP
    http_req_t *req;
    bool shown;                             // the status line was handled
    char url[128];
    uint32_t got;                           // bytes downloaded (MAN_BUNDLE_MAX)
#endif
    FIL src;                                // --from: the file read
    bool src_open;
    char src_path[256];
    char buf[1024];
    // The bundle, a byte at a time: a line "@@ <topic>" starts a page.
    bool at_line_start;
    char hdr[MAN_TOPIC_MAX + 8];            // a line that may be a header, while it comes in
    size_t hdr_len;
    bool in_hdr;
    bool skip_line;                         // a '@' line too long for hdr: not a page, dropped
    bool dir_made;                          // MAN_DIR exists (made at the first page)
    stage_t st;                             // the page being written, staged in /sys/tmp
    bool f_open;
    char topic[MAN_TOPIC_MAX + 1];          // the page being written
    // The bundle as it comes in, staged for MAN_KEPT (#979); not when it is MAN_KEPT itself.
    stage_t kept;
    bool kept_open;
    unsigned pages, skipped;
    bool failed;
    bool clean;                             // --clean (the console's): ask to remove old pages
    uint32_t seq;                           // asked.seq when it started (forget_question())
    // The topics installed, for finding the old pages at the end (#747): a hash each
    // (topic_hash()). Two topics with one hash only keep an old page, never remove a new one.
    uint32_t keep[MAN_KEEP_MAX];
    unsigned nkeep;
    bool keep_full;                         // more than MAN_KEEP_MAX: old pages not looked for
    // Then the old pages: counted (or listed, for --clean) a few entries a step (scan_step()).
    bool scanning;
    DIR dir;
    unsigned stale;
    files_hold_t hold;              // the files hold (files.h), given back at the end
} install_job_t;

// FNV-1a over a topic (lower-cased already: man_topic_ok(), man_topic_of()).
static uint32_t topic_hash(const char *t) {
    uint32_t h = 2166136261u;
    for (; *t; t++)
        h = (h ^ (unsigned char)*t) * 16777619u;
    return h;
}

static bool topic_kept(const install_job_t *j, const char *topic) {
    uint32_t h = topic_hash(topic);
    for (unsigned i = 0; i < j->nkeep; i++)
        if (j->keep[i] == h)
            return true;
    return false;
}

#if SOS_HAVE_HTTP
// Where the bundle is fetched from: the commit this firmware was built from, and only that
// (#498: no fallback to main, a moving target). False for a build that isn't a commit.
static bool bundle_url(char *url, size_t url_cap) {
    return repo_url(sos_version, MAN_BUNDLE_PATH, url, url_cap);
}

// No pages to download for this firmware: a build from a dirty tree, or a commit not on GitHub.
// (Two calls: shell_eprintf() formats at most 255 bytes.)
static void no_pages_for_this_build(shell_t *sh) {
    shell_eprintf(sh, "man install: no pages for this firmware (%s) on GitHub; build from a "
                      "pushed commit, or install from a file on the console:\n", sos_version);
    shell_eprintf(sh, MAN_FROM_INBOX);
    shell_job_failed(sh);
}

static bool install_start(shell_t *sh, install_job_t *j) {
    http_opts_t o = { .method = "GET", .url = j->url };
    const char *err;
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "man install: %s\n", err);
        shell_job_failed(sh);
        return false;
    }
    j->shown = false;
    return true;
}
#endif

// The page being written is cut short (the download failed or was stopped): dropped.
static void drop_page(install_job_t *j) {
    if (!j->f_open)
        return;
    stage_abort(&j->st);
    j->f_open = false;
}

// The page being written is complete: into place.
static void finish_page(shell_t *sh, install_job_t *j) {
    if (!j->f_open)
        return;
    FRESULT fr = stage_commit(&j->st);     // the old page stays until the new one replaces it
    j->f_open = false;
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", j->st.target, files_error(fr));
        shell_job_failed(sh);
        j->skipped++;
    } else {
        j->pages++;
        if (j->nkeep < MAN_KEEP_MAX)
            j->keep[j->nkeep++] = topic_hash(j->topic);
        else
            j->keep_full = true;
    }
}

// A header line came in: start its page (an unusable topic is skipped: its text goes nowhere).
// The directory is made at the first page, so a download that fails before any leaves none.
static void start_page(shell_t *sh, install_job_t *j, char *topic) {
    finish_page(sh, j);
    if (!man_topic_ok(topic)) {
        j->skipped++;
        return;
    }
    char final[sizeof(MAN_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
    snprintf(j->topic, sizeof(j->topic), "%s", topic);
    page_path(final, sizeof(final), MAN_DIR, topic);
    if (!j->dir_made) {
        // /sys is written by SOS from any shell, but only from the fixed source (the firmware's
        // own commit; docs/design/fs-layout.md §3.1), so there is no files_write_allowed() here.
        FRESULT fr = (FRESULT)files_make_dirs(MAN_DIR, true);
        if (fr != FR_OK) {
            shell_eprintf(sh, "man install: %s: %s\n", MAN_DIR, files_error(fr));
            shell_job_failed(sh);
            j->failed = true;
            return;
        }
        j->dir_made = true;
    }
    FRESULT fr = stage_open(&j->st, final);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", final, files_error(fr));
        shell_job_failed(sh);
        j->skipped++;
        return;
    }
    j->f_open = true;
}

static void write_text(shell_t *sh, install_job_t *j, const char *s, size_t n) {
    if (!j->f_open || !n)
        return;
    UINT wrote;
    FRESULT fr = f_write(&j->st.f, s, (UINT)n, &wrote);
    if (fr != FR_OK || wrote != n) {
        shell_eprintf(sh, "man install: writing %s: %s\n", j->topic,
                     fr != FR_OK ? files_error(fr) : "card full");
        shell_job_failed(sh);
        drop_page(j);
        j->skipped++;
        j->failed = true;
    }
}

// Take n bytes of the bundle: text goes to the page being written, a line "@@ <topic>" starts
// the next page. A line that begins with '@' is held until its end shows what it is.
static void take(shell_t *sh, install_job_t *j, const char *s, size_t n) {
    if (j->kept_open) {                     // the copy kept at the end (#979)
        UINT wrote;
        FRESULT fr = man_kept_write(&j->kept.f, s, (UINT)n, &wrote);
        if (fr != FR_OK || wrote != n) {    // as if it never opened: the pages go on
            shell_eprintf(sh, "man install: writing " MAN_KEPT ": %s (the bundle won't be "
                              "kept)\n", fr != FR_OK ? files_error(fr) : "card full");
            stage_abort(&j->kept);
            j->kept_open = false;
        }
    }
    size_t from = 0;                        // text not written yet starts here
    for (size_t i = 0; i < n && !j->failed; i++) {
        char c = s[i];
        if (j->skip_line) {                 // the rest of a '@' line too long to be a header
            if (c == '\n') {
                j->skip_line = false;
                j->at_line_start = true;
                from = i + 1;
            }
            continue;
        }
        if (j->in_hdr) {
            if (c != '\n' && j->hdr_len < sizeof(j->hdr) - 1) {
                j->hdr[j->hdr_len++] = c;
                continue;
            }
            j->in_hdr = false;
            j->hdr[j->hdr_len] = '\0';
            if (c != '\n') {               // too long for a topic: not a page of ours
                finish_page(sh, j);        // whatever follows isn't the previous page's either
                j->skipped++;
                j->skip_line = true;
                continue;
            }
            if (!strncmp(j->hdr, "@@ ", 3)) {
                start_page(sh, j, j->hdr + 3);
                j->at_line_start = true;
                from = i + 1;
                continue;
            }
            write_text(sh, j, j->hdr, j->hdr_len);     // not a header: text, and so is c
            from = i;
        }
        if (j->at_line_start && c == '@') {
            write_text(sh, j, s + from, i - from);
            j->in_hdr = true;
            j->hdr_len = 1;
            j->hdr[0] = '@';
            j->at_line_start = false;
            continue;
        }
        j->at_line_start = c == '\n';
    }
    if (!j->in_hdr && !j->skip_line && from < n && !j->failed)
        write_text(sh, j, s + from, n - from);
}

__attribute__((weak)) FRESULT man_kept_write(FIL *f, const void *buf, UINT n, UINT *wrote) {
    return f_write(f, buf, n, wrote);
}

// The bundle is copied as it comes in, to be kept as MAN_KEPT once the install is complete
// (#979): what the last install brought, and `man install --from /sys/man.bundle` reinstalls it.
// Without the copy (a stage that can't open, or a write to it that fails) the install goes on
// and keeps nothing: the pages come first. Old pages are still counted (and --clean asks): they
// come from the topics this install wrote, not from the kept file.
static void keep_bundle(shell_t *sh, install_job_t *j) {
    FRESULT fr = stage_open(&j->kept, MAN_KEPT);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install: " MAN_KEPT ": %s (the bundle won't be kept)\n",
                      files_error(fr));
        return;
    }
    j->kept_open = true;
}

static bool job_free(install_job_t *j) {
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// The question `man install --clean` asks: the pages it listed, by topic hash (topic_hash());
// the removal takes only those. The console's alone (--clean is console only), so one at a time.
// Static, not on the heap: a session that ends unanswered drops the question without calling it
// (shell_core.c), and nothing is left to free.
static struct {
    uint32_t seq;                           // the question's number: an older one's answer is void
    files_card_t card;                      // the card the pages were listed on
    unsigned n;
    uint32_t h[MAN_CLEAN_MAX];
} asked;

// Any install that starts voids an open question: it may write a page the question listed (an
// install from SSH while the console's question waits).
static void forget_question(void) {
    asked.seq++;
    asked.n = 0;
}

static bool was_asked(uint32_t h) {
    for (unsigned i = 0; i < asked.n; i++)
        if (asked.h[i] == h)
            return true;
    return false;
}

// The removal of the pages listed, after 'yes': a few entries of MAN_DIR a step.
typedef struct {
    DIR dir;
    unsigned n;
    uint32_t h[MAN_CLEAN_MAX];              // the question's list, copied
    unsigned gone;
    char gone_text[MAN_GONE_TEXT];          // ", a, b" (the first names that fit)
    bool gone_more;
    files_hold_t hold;
} clean_job_t;

static bool clean_listed(const clean_job_t *c, uint32_t h) {
    for (unsigned i = 0; i < c->n; i++)
        if (c->h[i] == h)
            return true;
    return false;
}

// The removal ends (or stops): what went is said.
static bool clean_end(shell_t *sh, clean_job_t *c, const char *stopped) {
    f_closedir(&c->dir);
    if (c->gone)
        shell_eprintf(sh, "man install: removed %u old page%s: %s%s\n", c->gone,
                      c->gone == 1 ? "" : "s", c->gone_text + 2, c->gone_more ? ", ..." : "");
    if (stopped) {
        shell_eprintf(sh, "man install: %s: old pages may be left ('man install --clean' "
                          "again removes them)\n", stopped);
        shell_job_failed(sh);
    }
    files_release(c->hold);
    heap_release(HEAP_FILES, c);
    return false;
}

// Only "<topic>.txt" names (man_topic_of()) that were listed: any other file, and directories,
// stay.
static bool clean_step(shell_t *sh, void *arg, bool cancel) {
    clean_job_t *c = arg;
    if (cancel)
        return clean_end(sh, c, "stopped");
    if (files_card_changed(c->hold))
        return clean_end(sh, c, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < MAN_STEP_US) {
        FILINFO fi;
        FRESULT fr = f_readdir(&c->dir, &fi);
        if (fr != FR_OK) {
            shell_eprintf(sh, "man install: %s: %s\n", MAN_DIR, files_error(fr));
            return clean_end(sh, c, "reading the pages failed");
        }
        if (!fi.fname[0])
            return clean_end(sh, c, NULL);
        char topic[MAN_TOPIC_MAX + 1];
        if ((fi.fattrib & AM_DIR) || !man_topic_of(fi.fname, topic, sizeof(topic)) ||
            !clean_listed(c, topic_hash(topic)))
            continue;
        char path[sizeof(MAN_DIR) + sizeof(fi.fname) + 1];
        snprintf(path, sizeof(path), MAN_DIR "/%s", fi.fname);
        fr = f_unlink(path);
        if (fr != FR_OK) {
            shell_eprintf(sh, "man install: %s: old page not removed: %s\n", path,
                          files_error(fr));
            shell_job_failed(sh);
            continue;
        }
        c->gone++;
        size_t len = strlen(c->gone_text);
        if (!c->gone_more && len + 2 + strlen(topic) < sizeof(c->gone_text))
            snprintf(c->gone_text + len, sizeof(c->gone_text) - len, ", %s", topic);
        else
            c->gone_more = true;
    }
    return true;
}

// The answer to "Remove these?": exactly 'yes' removes the pages listed, anything else none.
static void on_clean_answer(shell_t *sh, char *answer, void *arg) {
    bool current = (uint32_t)(uintptr_t)arg == asked.seq && asked.n;
    unsigned n = asked.n;
    asked.n = 0;                            // answered: the list is the removal's now
    if (!current) {
        shell_eprintf(sh, "man install --clean: another install ran since the list: nothing "
                          "removed\n");
        return;
    }
    if (!answer || strcmp(answer, "yes") != 0) {
        shell_eprintf(sh, "man install --clean: nothing removed\n");
        return;
    }
    if (files_card_changed(asked.card)) {   // a card pulled while the question waited (#446)
        shell_eprintf(sh, "man install --clean: " FILES_CARD_CHANGED ": nothing removed\n");
        shell_job_failed(sh);
        return;
    }
    clean_job_t *c = heap_zalloc(HEAP_FILES, sizeof(*c));
    if (!c) {
        shell_eprintf(sh, "man install --clean: out of memory: nothing removed\n");
        shell_job_failed(sh);
        return;
    }
    c->n = n;
    memcpy(c->h, asked.h, n * sizeof(c->h[0]));
    FRESULT fr = f_opendir(&c->dir, MAN_DIR);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install --clean: %s: %s: nothing removed\n", MAN_DIR,
                      files_error(fr));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, c);
        return;
    }
    c->hold = files_hold();
    shell_run_job(sh, clean_step, c);
}

// The old pages counted (or, for --clean, listed): what comes next is said.
static bool scan_end(shell_t *sh, install_job_t *j) {
    f_closedir(&j->dir);
    if (!j->clean) {
        if (j->stale)
            shell_eprintf(sh, "man install: %u page%s in " MAN_DIR " not in this bundle: "
                              "'man install --clean'%s removes them\n", j->stale,
                          j->stale == 1 ? "" : "s", sh->io->admin ? "" : " on the console");
        return job_free(j);
    }
    if (!j->stale) {
        shell_eprintf(sh, "man install: no old pages: every page in " MAN_DIR " is in this "
                          "bundle\n");
        return job_free(j);
    }
    if (asked.seq != j->seq) {              // another install started meanwhile (from SSH)
        shell_eprintf(sh, "man install --clean: another install ran meanwhile: nothing "
                          "removed ('man install --clean' again asks)\n");
        return job_free(j);
    }
    if (j->stale > asked.n)
        shell_eprintf(sh, "  ... and %u more ('man install --clean' again lists them)\n",
                      j->stale - asked.n);
    asked.card = j->hold;
    // What was typed while the install ran must not answer: the list hadn't been shown.
    if (!shell_in_background(sh)) {
        memset(sh->ahead, 0, sizeof(sh->ahead));
        sh->ahead_len = 0;
    }
    // Bound by its number: an answer to an older question removes nothing.
    shell_ask(sh, "Remove these? Type 'yes': ", false, on_clean_answer,
              (void *)(uintptr_t)asked.seq);
    return job_free(j);
}

// A few entries of MAN_DIR a step: a page whose topic the bundle didn't have is counted, and
// for --clean listed (the first MAN_CLEAN_MAX). Only "<topic>.txt" names (man_topic_of()).
// Nothing is removed here.
static bool scan_step(shell_t *sh, install_job_t *j, bool cancel) {
    if (cancel) {
        f_closedir(&j->dir);
        return job_free(j);
    }
    if (files_card_changed(j->hold)) {
        f_closedir(&j->dir);
        shell_eprintf(sh, "man install: stopped: " FILES_CARD_CHANGED "\n");
        shell_job_failed(sh);
        return job_free(j);
    }
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < MAN_STEP_US) {
        if (j->clean && shell_write_space(sh) < MAN_TOPIC_MAX + 48)
            return true;                    // wait for the client to read the list
        FILINFO fi;
        FRESULT fr = f_readdir(&j->dir, &fi);
        if (fr != FR_OK) {
            f_closedir(&j->dir);
            shell_eprintf(sh, "man install: %s: %s (old pages not looked for)\n", MAN_DIR,
                          files_error(fr));
            shell_job_failed(sh);
            return job_free(j);
        }
        if (!fi.fname[0])
            return scan_end(sh, j);
        char topic[MAN_TOPIC_MAX + 1];
        if ((fi.fattrib & AM_DIR) || !man_topic_of(fi.fname, topic, sizeof(topic)) ||
            topic_kept(j, topic))
            continue;
        if (j->clean && !j->stale)
            shell_eprintf(sh, "pages in " MAN_DIR " not in this bundle:\n");
        j->stale++;
        uint32_t h = topic_hash(topic);
        if (j->clean && asked.seq == j->seq && asked.n < MAN_CLEAN_MAX && !was_asked(h)) {
            asked.h[asked.n++] = h;
            shell_eprintf(sh, "  %s\n", topic);
        }
    }
    return true;
}

// After an install that completed with every page of the bundle in place: the old pages are
// looked for, as the job's last phase (true: started). Not after a partial install (a failure,
// a stop, a card change, a skipped page), nor when the bundle gave no page.
static bool scan_start(shell_t *sh, install_job_t *j) {
    if (j->keep_full) {
        shell_eprintf(sh, "man install: over %u pages: old pages not looked for\n",
                      MAN_KEEP_MAX);
        return false;
    }
    FRESULT fr = f_opendir(&j->dir, MAN_DIR);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install: %s: %s (old pages not looked for)\n", MAN_DIR,
                      files_error(fr));
        shell_job_failed(sh);
        return false;
    }
    j->scanning = true;
    return true;
}

static bool install_end(shell_t *sh, install_job_t *j, bool ok) {
    if (ok)
        finish_page(sh, j);
    else
        drop_page(j);                       // cut short: the pages before it stay whole
#if SOS_HAVE_HTTP
    http_close(j->req);
#endif
    bool from = j->src_open;
    if (j->src_open)
        f_close(&j->src);                   // the source stays on the card (#979)
    j->src_open = false;
    bool complete = ok && j->pages && !j->skipped && !j->failed;
    if (j->kept_open) {
        j->kept_open = false;
        if (!complete) {
            stage_abort(&j->kept);          // only a complete install's bundle is kept
        } else {
            FRESULT fr = stage_commit(&j->kept);
            if (fr != FR_OK) {
                shell_eprintf(sh, "man install: " MAN_KEPT ": %s (the bundle isn't kept)\n",
                              files_error(fr));
                shell_job_failed(sh);
            }
        }
    }
    if (ok) {
        shell_eprintf(sh, "man install: %u page%s installed in " MAN_DIR "%s\n", j->pages,
                     j->pages == 1 ? "" : "s", j->skipped ? " (some skipped, see above)" : "");
        if (j->pages)
            shell_eprintf(sh, "'man' lists them, 'man <topic>' shows one\n");
        // A file with no "@@ <topic>" line gave no page (#498, F176).
        if (from && !j->pages && !j->skipped)
            shell_eprintf(sh, "%s: not a page bundle (no \"@@ <topic>\" line)\n", j->src_path);
        if (complete && scan_start(sh, j))
            return true;
        if (j->clean && !complete)
            shell_eprintf(sh, "man install: not complete: no old pages looked for\n");
    }
    return job_free(j);
}

// --from: the bundle from the card, a buffer at a time.
// A card pulled and put back since the start (#446): the pages and the bundle are names on
// another card. Stopped, with nothing more written or removed.
static bool card_changed(shell_t *sh, install_job_t *j) {
    if (!files_card_changed(j->hold))
        return false;
    shell_eprintf(sh, "man install: stopped: " FILES_CARD_CHANGED "\n");
    shell_job_failed(sh);
    return true;
}

static bool install_file_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (j->scanning)
        return scan_step(sh, j, cancel);
    if (cancel || card_changed(sh, j))
        return install_end(sh, j, false);
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < MAN_STEP_US) {
        UINT n = 0;
        FRESULT fr = f_read(&j->src, j->buf, sizeof(j->buf), &n);
        if (fr != FR_OK) {
            shell_eprintf(sh, "man install: %s: %s\n", j->src_path, files_error(fr));
            shell_job_failed(sh);
            return install_end(sh, j, false);
        }
        if (!n)
            return install_end(sh, j, !j->failed);
        take(sh, j, j->buf, n);
        if (j->failed)
            return install_end(sh, j, false);
    }
    return true;
}

static void install_from(shell_t *sh, const char *arg, bool clean) {
    if (!sh->io->admin) {
        shell_eprintf(sh, "man install --from: console only (it names the source of the pages)\n");
        shell_job_failed(sh);
        return;
    }
    char src[sizeof(((install_job_t *)0)->src_path)];
    if (!*arg || !path_resolve(sh->cwd, arg, src, sizeof(src))) {
        shell_eprintf(sh, "usage: man install [--clean] --from <file>\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    install_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    snprintf(j->src_path, sizeof(j->src_path), "%s", src);
    FRESULT fr = f_open(&j->src, j->src_path, FA_READ);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", j->src_path, files_error(fr));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->src_open = true;
    j->at_line_start = true;
    j->clean = clean;
    shell_eprintf(sh, "installing from %s\n", j->src_path);
    if (strcasecmp(j->src_path, MAN_KEPT) != 0)    // a reinstall from the kept copy keeps it
        keep_bundle(sh, j);
    forget_question();
    j->seq = asked.seq;
    j->hold = files_hold();
    shell_run_job(sh, install_file_step, j);
}

#if SOS_HAVE_HTTP
static bool install_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (j->scanning)
        return scan_step(sh, j, cancel);
    if (cancel || card_changed(sh, j))
        return install_end(sh, j, false);
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < MAN_STEP_US) {
        http_state_t s = http_poll(j->req);
        if (s == HTTP_FAILED) {
            shell_eprintf(sh, "man install: %s: %s\n", j->url, http_error(j->req));
            shell_job_failed(sh);
            return install_end(sh, j, false);
        }
        if (s < HTTP_BODY)
            return true;
        if (!j->shown) {
            j->shown = true;
            int status = http_response(j->req)->status;
            if (status == 404) {                // this commit isn't on GitHub: nothing else is
                no_pages_for_this_build(sh);    // tried (#498)
                return install_end(sh, j, false);
            }
            if (status != 200) {
                shell_eprintf(sh, "man install: %s: HTTP %d\n", j->url, status);
                shell_job_failed(sh);
                return install_end(sh, j, false);
            }
            shell_eprintf(sh, "downloading %s\n", j->url);
        }
        int n = http_read(j->req, j->buf, sizeof(j->buf));
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE) {
                shell_eprintf(sh, "man install: %s: %s\n", j->url, http_error(j->req));
                shell_job_failed(sh);
                return install_end(sh, j, false);
            }
            return install_end(sh, j, !j->failed);
        }
        if (n == 0)
            return true;                    // nothing more yet
        j->got += (uint32_t)n;
        if (j->got > MAN_BUNDLE_MAX) {      // not a page bundle (#498, F177): the page under
            shell_eprintf(sh, "man install: %s: over %u KB: not a page bundle\n", j->url,
                          MAN_BUNDLE_MAX / 1024);       // way is dropped, those before kept
            shell_job_failed(sh);
            return install_end(sh, j, false);
        }
        take(sh, j, j->buf, (size_t)n);
        if (j->failed)
            return install_end(sh, j, false);
    }
    return true;
}

static void install(shell_t *sh, bool clean) {
    if (!sdcard_mount(sh))
        return;
    install_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (!bundle_url(j->url, sizeof(j->url))) {
        no_pages_for_this_build(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->at_line_start = true;
    j->clean = clean;
    if (!install_start(sh, j)) {
        heap_release(HEAP_FILES, j);
        return;
    }
    keep_bundle(sh, j);
    forget_question();
    j->seq = asked.seq;
    j->hold = files_hold();
    shell_run_job(sh, install_step, j);
}

// No pages on the card: offer the download.
static void on_install_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (answer && (!strcasecmp(answer, "y") || !strcasecmp(answer, "yes")))
        install(sh, false);
    else
        shell_eprintf(sh, MAN_HOW_TO_INSTALL);
}

static void offer_install(shell_t *sh) {
    if (shell_output_piped(sh)) {           // `man x | head`: no question in a pipeline
        shell_eprintf(sh, MAN_HOW_TO_INSTALL);
        shell_job_failed(sh);
        return;
    }
    char url[128];
    if (!bundle_url(url, sizeof(url))) {    // nothing to download for this build
        shell_eprintf(sh, MAN_HOW_TO_INSTALL);
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "No manual pages on the card. Download them from GitHub?\n  %s\n", url);
    shell_ask(sh, "Download now? [y/N] ", false, on_install_answer, NULL);
}
#else
// No HTTP client in this image (SOS_FEATURE_HTTP off): the pages come over SFTP or by hand.
static void install(shell_t *sh, bool clean) {
    (void)clean;
    shell_eprintf(sh, "man install: not in this build (no HTTP client); " MAN_HOW_TO_INSTALL);
    shell_job_failed(sh);
}

static void offer_install(shell_t *sh) {
    shell_eprintf(sh, MAN_HOW_TO_INSTALL);
    shell_job_failed(sh);
}
#endif

// --- the listing ---------------------------------------------------------------------------------

typedef struct {
    char name[MAN_TOPIC_MAX + 1];
    bool local;                             // in MAN_USER_DIR, the user's own (#979)
} list_entry_t;

typedef struct {
    DIR dir;
    bool dir_open;
    bool reading_local;                     // phase 1 is in MAN_USER_DIR now
    bool more;                              // more pages than fit the list
    bool local_shown;                       // the local pages' heading is out
    unsigned count, next;
    list_entry_t names[MAN_PAGES_MAX];
    char head[MAN_HEAD_BYTES + 1];
    char desc[MAN_DESC_MAX * 2 + 8];        // filtered: a replaced byte may grow to '.'
    FIL f;
    files_hold_t hold;              // the files hold (files.h), given back at the end
} list_job_t;

// The installed pages first, then the user's own: each by name.
static int by_name(const void *a, const void *b) {
    const list_entry_t *x = a, *y = b;
    if (x->local != y->local)
        return x->local ? 1 : -1;
    return strcmp(x->name, y->name);
}

// The description from the start of a page: the first non-empty line after NAME, without its
// indentation and without the "<topic> - " that opens it. Filtered for the terminal.
static const char *describe(list_job_t *j, const char *name, size_t len) {
    j->head[len] = '\0';
    char *p = j->head;
    if (!strncmp(p, "NAME", 4)) {
        p = strchr(p, '\n');
        p = p ? p + 1 : j->head + len;
    }
    while (*p == ' ' || *p == '\n' || *p == '\r')
        p++;
    size_t nl = strlen(name);
    if (!strncmp(p, name, nl) && !strncmp(p + nl, " - ", 3))
        p += nl + 3;
    char *end = strchr(p, '\n');
    if (end)
        *end = '\0';
    while (*p == ' ')
        p++;
    size_t n = strlen(p);
    if (n > MAN_DESC_MAX)
        n = MAN_DESC_MAX;                   // may cut a UTF-8 character: the filter shows '.'
    termtext_t t = TERMTEXT_INIT;
    size_t o = termtext_filter(&t, (const uint8_t *)p, n, j->desc);
    o += termtext_flush(&t, j->desc + o);
    j->desc[o] = '\0';
    return j->desc;
}

static bool list_done(shell_t *sh, list_job_t *j) {
    (void)sh;
    if (j->dir_open)
        f_closedir(&j->dir);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    if (cancel)
        return list_done(sh, j);
    if (j->dir_open) {                      // phase 1: the names, 16 entries per pass
        for (int i = 0; i < 16; i++) {
            FILINFO fi;
            FRESULT fr = f_readdir(&j->dir, &fi);
            if (fr != FR_OK) {
                shell_eprintf(sh, "man: %s\n", files_error(fr));
                shell_job_failed(sh);
                return list_done(sh, j);
            }
            if (!fi.fname[0]) {
                f_closedir(&j->dir);
                j->dir_open = false;
                if (!j->reading_local && f_opendir(&j->dir, MAN_USER_DIR) == FR_OK) {
                    j->dir_open = j->reading_local = true;
                    return true;            // then the user's own pages
                }
                if (!j->count) {            // (have_pages() saw some: gone meanwhile)
                    shell_eprintf(sh, MAN_HOW_TO_INSTALL);
                    return list_done(sh, j);
                }
                qsort(j->names, j->count, sizeof(j->names[0]), by_name);
                shell_printf(sh, "manual pages ('man <topic>' shows one; in it, q quits, h lists the keys):\n");
                return true;
            }
            // The same pages Tab offers: ".txt" in any case (FAT), a topic's name.
            char topic[MAN_TOPIC_MAX + 1];
            if ((fi.fattrib & AM_DIR) || !man_topic_of(fi.fname, topic, sizeof(topic)))
                continue;
            if (j->count == MAN_PAGES_MAX) {
                j->more = true;
                continue;
            }
            strcpy(j->names[j->count].name, topic);
            j->names[j->count++].local = j->reading_local;
        }
        return true;
    }
    // Phase 2: a line per page.
    for (int i = 0; i < MAN_PER_PASS; i++) {
        if (shell_write_space(sh) < MAN_LIST_LINE)
            return true;                    // wait for the client to read
        if (j->next == j->count) {
            if (j->more)
                shell_eprintf(sh, "... and more: only %u are listed\n", MAN_PAGES_MAX);
            return list_done(sh, j);
        }
        const list_entry_t *e = &j->names[j->next++];
        const char *name = e->name;
        if (e->local && !j->local_shown) {
            j->local_shown = true;
            shell_printf(sh, "local pages (" MAN_USER_DIR "):\n");
        }
        char path[sizeof(MAN_USER_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
        page_path(path, sizeof(path), e->local ? MAN_USER_DIR : MAN_DIR, name);
        UINT got = 0;
        if (f_open(&j->f, path, FA_READ) == FR_OK) {
            f_read(&j->f, j->head, MAN_HEAD_BYTES, &got);
            f_close(&j->f);
        }
        shell_printf(sh, "  %-*s %s\n", 12, name, describe(j, name, got));
    }
    return true;
}

static void list_pages(shell_t *sh) {
    if (!sdcard_mount(sh))
        return;
    bool installed = have_pages(MAN_DIR);
    if (!installed && !have_pages(MAN_USER_DIR)) {
        offer_install(sh);
        return;
    }
    list_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    // Only the user's own pages: phase 1 starts in MAN_USER_DIR.
    const char *first = installed ? MAN_DIR : MAN_USER_DIR;
    FRESULT fr = f_opendir(&j->dir, first);
    if (fr != FR_OK) {
        shell_eprintf(sh, "man: %s: %s\n", first, files_error(fr));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->dir_open = true;
    j->reading_local = !installed;
    j->hold = files_hold();
    shell_run_job(sh, list_step, j);
}

// --- a page --------------------------------------------------------------------------------------

// The page for `topic`: the installed one in /sys/man, else the user's own in /var/man (#979).
static void show_page(shell_t *sh, const char *topic) {
    char path[sizeof(MAN_USER_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
    page_path(path, sizeof(path), MAN_DIR, topic);
    if (!sdcard_mount(sh))
        return;
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        page_path(path, sizeof(path), MAN_USER_DIR, topic);
        fr = f_stat(path, &fi);
    }
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        if (!have_pages(MAN_DIR) && !have_pages(MAN_USER_DIR)) {
            offer_install(sh);
            return;
        }
        shell_eprintf(sh, "man: no page for '%s' ('man' lists the pages, 'help' the commands)\n",
                     topic);
        shell_job_failed(sh);
        return;
    }
    if (fr != FR_OK) {
        shell_eprintf(sh, "man: %s: %s\n", path, files_error(fr));
        shell_job_failed(sh);
        return;
    }
    if ((fi.fattrib & AM_DIR) || fi.fsize == 0) {
        shell_eprintf(sh, "man: %s: not a page\n", path);
        shell_job_failed(sh);
        return;
    }
    if (shell_output_piped(sh)) {           // `man wifi | head 12`: the text, not the pager
        files_cat(sh, "man", path);         // a job: a page can be long
        return;
    }
    char name[MAN_TOPIC_MAX + 8];
    snprintf(name, sizeof(name), "man %s", topic);
    edit_view_file(sh, path, name);
}

// Tab after `man`: `install`, and the topics of the pages on the card, installed and the user's
// own. They come through the file lister (files.c): only while the card is mounted, at most 256
// entries a directory.
typedef struct {
    shell_value_fn fn;
    void *arg;
} man_tab_t;

static void man_tab_entry(const char *name, bool is_dir, void *arg) {
    man_tab_t *t = arg;
    char topic[MAN_TOPIC_MAX + 1];
    if (!is_dir && man_topic_of(name, topic, sizeof(topic)))
        t->fn(topic, NULL, t->arg);
}

void man_tab_topics(shell_t *sh, shell_value_fn fn, void *arg) {
    if (SOS_HAVE_HTTP || sh->io->admin)     // without HTTP, only the console's --from installs
        fn("install", NULL, arg);
    man_tab_t t = {fn, arg};
    shell_list_dir(sh, MAN_DIR, man_tab_entry, &t);
    shell_list_dir(sh, MAN_USER_DIR, man_tab_entry, &t);
}

// "--clean" at the start of `s` as a word of its own: skipped (with the spaces after it).
static bool take_clean(const char **s) {
    if (strncmp(*s, "--clean", 7) || ((*s)[7] && (*s)[7] != ' '))
        return false;
    *s += 7;
    while (**s == ' ')
        (*s)++;
    return true;
}

static void install_usage(shell_t *sh) {
    shell_eprintf(sh, "usage: man [<topic>]   a topic is a command name, like 'man wifi'\n"
                      "       man install [--clean]   download the pages from GitHub\n");
    shell_eprintf(sh, "       man install [--clean] --from <file>   install a bundle on the "
                      "card (console)\n"
                      "       --clean: then remove the pages the bundle doesn't have, after a "
                      "question (console)\n");
    shell_job_failed(sh);
}

void man_command(shell_t *sh, char *args) {
    if (!args || !*args) {
        list_pages(sh);
        return;
    }
    if (!strncmp(args, "install", 7) && (args[7] == ' ' || !args[7])) {
        // man install [--clean] [--from <file>], or --clean after the file.
        const char *a = args + 7;
        while (*a == ' ')
            a++;
        bool clean = take_clean(&a);
        bool from = !strncmp(a, "--from", 6) && (a[6] == ' ' || !a[6]);
        if (*a && !from) {
            install_usage(sh);
            return;
        }
        char file[256] = "";
        if (from) {
            a += 6;
            while (*a == ' ')
                a++;
            snprintf(file, sizeof(file), "%s", a);
            size_t n = strlen(file);
            if (n >= 8 && !strcmp(file + n - 8, " --clean")) {
                clean = true;
                file[n - 8] = '\0';
                for (n -= 8; n && file[n - 1] == ' '; n--)
                    file[n - 1] = '\0';
            }
        }
        if (clean && !sh->io->admin) {      // it removes pages from /sys
            shell_eprintf(sh, "man install: --clean is console only: installing without it\n");
            clean = false;
        }
        if (from)
            install_from(sh, file, clean);
        else
            install(sh, clean);
        return;
    }
    if (strchr(args, ' ') || !man_topic_ok(args)) {
        install_usage(sh);
        return;
    }
    show_page(sh, args);
}
