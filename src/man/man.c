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
// `man install` fetches one file, man/pages.tar.gz, built from the repository's pages by
// tools/man-bundle.sh: a gzipped tar of <topic>.txt files (#991). It is taken from the commit the
// firmware was built from: a release's pages match it, and between releases, when the archive
// isn't rebuilt, they can be older. A build that isn't a pushed commit has none to download. The
// download goes to the card first, and nothing is installed from it until it is complete and the
// connection is closed: then it is read twice, once to check all of it (gzip's CRC, the tar, each
// entry against a whitelist) and once to install the pages. A download or an archive that fails
// installs nothing. Each page is staged in /sys/tmp and moved into place when it is complete
// (files/stage.h), so a card error or Ctrl-C while the pages are written leaves those before it
// new and the rest old, and a power cut leaves each page old or new. A complete install keeps the
// archive as /sys/man.tgz and counts the pages in /sys/man the archive didn't have (a command
// removed or renamed since, #747). It removes none (#979): `man install --clean`, as root, lists
// them and removes them once the answer is 'yes'. A partial install neither keeps the archive nor
// counts or removes anything.

#include "man/man.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/repo_url.h"
#include "core/version.h"
#include "edit/edit.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/stage.h"
#include "files/sdcard.h"
#include "files/bigjob.h"
#include "files/tar_parse.h"
#include "files/unz.h"
#include "fs/fs.h"
#include "man/man_topic.h"
#include "net/http.h"
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "sos_bundle_hashes.h"      // generated: cmake/bundle_hashes.cmake
#include "shell/complete.h"
#include "shell/termtext.h"

#define MAN_DIR         CARD_MAN_DIR
#define MAN_USER_DIR    CARD_USER_MAN   // the user's own pages (#979)
#define MAN_KEPT        CARD_MAN_ARCHIVE // the last complete install's archive (#979, #991)
#define MAN_OLD_KEPT    CARD_SYS "/man.bundle" // the same before #991: removed by an install
#define MAN_PAGES_MAX   256             // pages the listing can sort, of each directory
#define MAN_NAMES_BYTES 3072            // and their names: about 8 bytes each today
#define MAN_HEAD_BYTES  256             // the start of a page: NAME and its description line
#define MAN_DESC_MAX    64              // description shown in the listing
// A listing line: 2 spaces, the name, a space, the description (the filter may grow it by a
// few bytes), CRLF.
#define MAN_LIST_LINE   (MAN_TOPIC_MAX + MAN_DESC_MAX + 16)
#define MAN_PER_PASS    4               // pages opened per job step
#define MAN_ARCHIVE_PATH "man/pages.tar.gz"     // in the repository (core/repo_url.h)
// The download's cap: an archive of today's 117 pages is ~150 KB, so 256 KB leaves them room to
// grow 1.7 times. Pages past that need a larger cap here; a download over it isn't the archive.
#define MAN_ARCHIVE_MAX (256u * 1024)
#define MAN_PAGE_MAX    (64u * 1024)            // one page (the longest, mail.txt, is 13.6 KB)
#define MAN_INFLATED_MAX (1024u * 1024)         // the tar inflated (~270 KB today): no zip bomb
#define MAN_SKIPS_SHOWN 8               // refused entries named; the rest are counted
#define MAN_STEP_US     20000           // most of a main-loop pass the install job takes
#define MAN_KEEP_MAX    192             // pages an archive may have (117 today; tools/man-bundle.sh)
#define MAN_GONE_TEXT   160             // the names `removed N old pages:` lists
#define MAN_CLEAN_MAX   64              // pages one `man install --clean` question lists

// How to install from a file when the board can't download: root puts the archive in /var/conf,
// where no other user can change it (tools/man-install.sh root@<host> does, over SFTP, and runs
// the install), and --from takes it from there (users.md §8.1). Not one call: shell_eprintf()
// formats at most 255 bytes.
static void from_hint(shell_t *sh) {
    shell_eprintf(sh, "from this machine, as root: tools/man-install.sh root@<host> puts the "
                      "archive in " CARD_CONF " and installs it\n");
    shell_eprintf(sh, "or put it in " CARD_CONF "/man.tgz yourself (root over SFTP) and, as "
                      "root: man install --from " CARD_CONF "/man.tgz\n");
}

#if !SOS_HAVE_PROGRAMS_ONLY
static void how_to_install(shell_t *sh) {
    shell_eprintf(sh, "no manual pages on the card: 'man install' downloads them from GitHub (the "
                      "board needs\nthe network); or ");
    from_hint(sh);
}
#endif

static void page_path(char *out, size_t cap, const char *dir, const char *topic) {
    snprintf(out, cap, "%s/%s" MAN_EXT, dir, topic);
}

// A page's file name: "<topic>.txt" (man_topic_of()).
#define MAN_NAME_CAP    (MAN_TOPIC_MAX + sizeof(MAN_EXT))

// The next entry of `d`, one only (the jobs bound their steps by entries read): *end at the end;
// else topic[0] and name[0] set when it is a page, a file named <topic>.txt (man_topic_of()),
// and both empty for anything else.
// `topic` holds MAN_TOPIC_MAX + 1 bytes, `name` MAN_NAME_CAP. Not inlined: the fs_stat_t (296
// bytes) is on this frame only while the entry is read, not under the steps' other calls.
static __attribute__((noinline)) fs_err_t next_entry(fs_dir_t *d, char *topic, char *name,
                                                     bool *end) {
    fs_stat_t st;
    topic[0] = name[0] = '\0';
    fs_err_t err = fs_readdir_name(d, &st);
    *end = err == FS_OK && !st.name[0];
    if (err != FS_OK || *end || st.kind != FS_KIND_FILE ||
        !man_topic_of(st.name, topic, MAN_TOPIC_MAX + 1)) {
        topic[0] = '\0';
        return err;
    }
    memcpy(name, st.name, strlen(st.name) + 1);     // man_topic_of(): under MAN_NAME_CAP
    return FS_OK;
}

#if !SOS_HAVE_PROGRAMS_ONLY
// Is there at least one page in `dir`? (A /sys/man left empty by a failed download counts as no
// pages, so the offer to download comes again.) Read as `sh` asks (files_cred()). Not inlined,
// so that its handle isn't on its callers' frames.
static __attribute__((noinline)) bool have_pages(shell_t *sh, const char *dir) {
    fs_dir_t d;
    if (fs_opendir(&d, files_cred(sh), dir) != FS_OK)
        return false;
    bool found = false, end = false;
    char topic[MAN_TOPIC_MAX + 1], name[MAN_NAME_CAP];
    while (!found && next_entry(&d, topic, name, &end) == FS_OK && !end)
        found = topic[0] != '\0';
    fs_closedir(&d);
    return found;
}

#endif
// --- installing ----------------------------------------------------------------------------------
//
// The archive comes from GitHub (`man install`, any shell: a fixed source, the firmware's own
// commit and nothing else, #498) or from a file on the card (`man install --from <file>`, console
// only: the only shell that may name the source of a /sys file; docs/design/fs-layout.md §3.1).
//
// One job, in phases (#991):
//   download  GitHub only: the body into a stage of MAN_KEPT (/sys/tmp/<n>.new), nothing else
//             written; then the connection closes, so TLS's heap is free before zlib's is taken.
//   verify    the archive read whole, inflated and parsed, writing nothing: gzip's CRC, the tar's
//             end, and every entry through the whitelist (page_entry()). Anything wrong, or any
//             entry refused, ends the install here, with no page touched.
//   write     the same again from the start, each page staged and moved into place.
//   scan      after a complete install: the old pages counted, or listed for --clean.
// --from reads its file in place, copying it into the stage of MAN_KEPT as the verify pass reads
// it (not when the file is MAN_KEPT itself). Only a complete install commits that stage.

// The unpacking, taken once the download is over: zlib's decoder (GZ_HEAP of its own), the tar
// parser (~8 KB: its pax and name buffers) and a buffer of inflated bytes. Freed at the end.
typedef struct {
    unz_t unz;
    tar_t tar;
    uint8_t out[1024];                      // inflated bytes, given to the parser
    const uint8_t *cur;                     // the part of `out` the parser hasn't taken
    size_t cur_len;
    size_t in_pos, in_len;                  // the job's buf: read, not yet inflated
    bool eof;                               // the source is read to its end
    bool tar_ended;                         // the tar's end came: the rest only checks the CRC
    bool page;                              // the entry being read is a page this pass takes
    uint32_t seen[MAN_KEEP_MAX];            // the pages met in this pass, by topic_hash()
    unsigned nseen;
} unpack_t;

typedef enum { PHASE_DOWNLOAD, PHASE_VERIFY, PHASE_WRITE, PHASE_SCAN } install_phase_t;

typedef struct {
    install_phase_t phase;
    http_req_t *req;
    bool shown;                             // the status line was handled
    char url[128];
    uint32_t got;                           // bytes downloaded (MAN_ARCHIVE_MAX)
    wc_Sha256 sha;                          // of the download, as it is written
    bool sha_on;                            // sha initialised, not yet freed
    fs_file_t src;                          // what the passes read: --from's file, or the download
    bool src_open;
    char src_path[256];
    char buf[4096];                         // a download is written to the card a whole block at a time
    size_t have;                            // of a download, in buf: not yet written
    unpack_t *u;                            // the verify and write passes'
    stage_t st;                             // the page being written, staged in /sys/tmp
    bool f_open;
    bool dir_made;                          // MAN_DIR exists (made at the first page)
    char topic[MAN_TOPIC_MAX + 1];          // the page being written
    // The archive, staged for MAN_KEPT (#979): the download itself, or --from's file copied as
    // the first pass reads it (copying). Not when --from names MAN_KEPT.
    stage_t kept;
    bool kept_open;
    bool copying;
    unsigned pages, skipped;
    bool failed;
    bool clean;                             // --clean (the console's): ask to remove old pages
    uint32_t seq;                           // asked.seq when it started (forget_question())
    // The topics installed, for finding the old pages at the end (#747): a hash each
    // (topic_hash()). Two topics with one hash only keep an old page, never remove a new one.
    uint32_t keep[MAN_KEEP_MAX];
    unsigned nkeep;
    // Then the old pages: counted (or listed, for --clean) a few entries a step (scan_step()).
    fs_dir_t dir;
    unsigned stale;
    const void *big;                        // the archive job slot (files/bigjob.h), or NULL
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

// Where the archive is fetched from: the commit this firmware was built from, and only that
// (#498: no fallback to main, a moving target). False for a build that isn't a commit.
static bool archive_url(char *url, size_t url_cap) {
    return repo_url(sos_version, MAN_ARCHIVE_PATH, url, url_cap);
}

// No pages to download for this firmware: a build from a dirty tree, or a commit not on GitHub.
// (Two calls: shell_eprintf() formats at most 255 bytes.)
static void no_pages_for_this_build(shell_t *sh) {
    shell_eprintf(sh, "man install: no pages for this firmware (%s) on GitHub; build from a "
                      "pushed commit, or install from a file:\n", sos_version);
    from_hint(sh);
    shell_job_failed(sh);
}

// The page being written is cut short (the install failed or was stopped): dropped.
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
    fs_err_t err = stage_commit(&j->st);     // the old page stays until the new one replaces it
    j->f_open = false;
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", j->st.target, fs_strerror(err));
        shell_job_failed(sh);
        j->skipped++;
    } else {
        j->pages++;
        if (j->nkeep < MAN_KEEP_MAX)        // (the whitelist takes no more pages than this)
            j->keep[j->nkeep++] = topic_hash(j->topic);
    }
}

// A page starts (the write pass). The directory is made at the first page.
static void start_page(shell_t *sh, install_job_t *j, const char *topic) {
    char final[sizeof(MAN_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
    snprintf(j->topic, sizeof(j->topic), "%s", topic);
    page_path(final, sizeof(final), MAN_DIR, topic);
    if (!j->dir_made) {
        // /sys is written by SOS from any shell, but only from the fixed source (the firmware's
        // own commit; docs/design/fs-layout.md §3.1), so no test of the shell's rights here,
        // and the layer is told it is the system writing.
        fs_err_t err = files_make_dirs(&FS_SYSTEM, MAN_DIR, true);
        if (err != FS_OK) {
            shell_eprintf(sh, "man install: %s: %s\n", MAN_DIR, fs_strerror(err));
            shell_job_failed(sh);
            j->failed = true;
            return;
        }
        j->dir_made = true;
    }
    fs_err_t err = stage_open(&j->st, &FS_SYSTEM, final);     // the fixed source, as above
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", final, fs_strerror(err));
        shell_job_failed(sh);
        j->skipped++;
        return;
    }
    j->f_open = true;
}

static void write_text(shell_t *sh, install_job_t *j, const uint8_t *s, size_t n) {
    if (!j->f_open || !n)
        return;
    size_t wrote;
    fs_err_t err = fs_write(&j->st.f, s, n, &wrote);
    if (err != FS_OK) {                     // FS_NOSPC: a short write
        shell_eprintf(sh, "man install: writing %s: %s\n", j->topic,
                     err != FS_NOSPC ? fs_strerror(err) : "card full");
        shell_job_failed(sh);
        drop_page(j);
        j->skipped++;
        j->failed = true;
    }
}

__attribute__((weak)) fs_err_t man_kept_write(fs_file_t *f, const void *buf, size_t n,
                                              size_t *wrote) {
    return fs_write(f, buf, n, wrote);
}

__attribute__((weak)) fs_err_t man_src_read(fs_file_t *f, void *buf, size_t n, size_t *got) {
    return fs_read(f, buf, n, got);
}

// Open the stage of MAN_KEPT. For --from, a failure only means nothing is kept (the pages come
// first); for a download it ends the install (the caller says so).
static bool keep_open(shell_t *sh, install_job_t *j) {
    fs_err_t err = stage_open(&j->kept, &FS_SYSTEM, MAN_KEPT);   // the fixed source (start_page())
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: " MAN_KEPT ": %s%s\n", fs_strerror(err),
                      j->copying ? " (the archive won't be kept)" : "");
        return false;
    }
    j->kept_open = true;
    return true;
}

// n bytes of the archive into the stage of MAN_KEPT. False if the write failed: the stage is
// dropped (and for --from the install goes on, keeping nothing).
static bool keep_write(shell_t *sh, install_job_t *j, const void *s, size_t n) {
    size_t wrote;
    fs_err_t err = man_kept_write(&j->kept.f, s, n, &wrote);
    if (err == FS_OK && wrote == n)
        return true;
    shell_eprintf(sh, "man install: writing " MAN_KEPT ": %s%s\n",
                  err != FS_OK && err != FS_NOSPC ? fs_strerror(err) : "card full",
                  j->copying ? " (the archive won't be kept)" : "");
    stage_abort(&j->kept);
    j->kept_open = false;
    j->copying = false;
    return false;
}

static void unpack_free(install_job_t *j) {
    if (!j->u)
        return;
    unz_end(&j->u->unz);
    heap_release(HEAP_FILES, j->u);
    j->u = NULL;
}

static bool job_free(install_job_t *j) {
    unpack_free(j);
    if (j->big)
        bigjob_end(j->big);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// The question `man install --clean` asks: the pages it listed, by topic hash (topic_hash());
// the removal takes only those. One at a time: a --clean is refused while another shell's question
// is open (install_begin()).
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
    fs_dir_t dir;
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
    fs_closedir(&c->dir);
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
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), MAN_STEP_US, round); round++) {
        char topic[MAN_TOPIC_MAX + 1], name[MAN_NAME_CAP];
        bool end;
        fs_err_t err = next_entry(&c->dir, topic, name, &end);
        if (err != FS_OK) {
            shell_eprintf(sh, "man install: %s: %s\n", MAN_DIR, fs_strerror(err));
            return clean_end(sh, c, "reading the pages failed");
        }
        if (end)
            return clean_end(sh, c, NULL);
        if (!topic[0] || !clean_listed(c, topic_hash(topic)))
            continue;
        char path[sizeof(MAN_DIR) + MAN_NAME_CAP];
        snprintf(path, sizeof(path), MAN_DIR "/%s", name);
        // Root's answer removes them (--clean is root's): as its shell.
        err = fs_remove(files_cred(sh), path);
        if (err != FS_OK) {
            shell_eprintf(sh, "man install: %s: old page not removed: %s\n", path,
                          fs_strerror(err));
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
    shell_job_ready(sh);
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
        shell_job_failed(sh);
        return;
    }
    if (!answer || strcmp(answer, "yes") != 0) {
        shell_eprintf(sh, "man install --clean: nothing removed\n");
        shell_job_failed(sh);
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
    fs_err_t err = fs_opendir(&c->dir, files_cred(sh), MAN_DIR);
    if (err != FS_OK) {
        shell_eprintf(sh, "man install --clean: %s: %s: nothing removed\n", MAN_DIR,
                      fs_strerror(err));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, c);
        return;
    }
    c->hold = files_hold();
    shell_log_change(sh, "man install --clean: %u old page%s removed from " MAN_DIR, c->n,
                     c->n == 1 ? "" : "s");
    shell_run_job(sh, clean_step, c);
}

// The old pages counted (or, for --clean, listed): what comes next is said.
static bool scan_end(shell_t *sh, install_job_t *j) {
    fs_closedir(&j->dir);
    if (!j->clean) {
        if (j->stale)
            shell_eprintf(sh, "man install: %u page%s in " MAN_DIR " not in this archive: "
                              "'man install --clean'%s removes them\n", j->stale,
                          j->stale == 1 ? "" : "s", shell_is_root(sh) ? "" : " as root");
        return job_free(j);
    }
    if (!j->stale) {
        shell_eprintf(sh, "man install: no old pages: every page in " MAN_DIR " is in this "
                          "archive\n");
        return job_free(j);
    }
    if (asked.seq != j->seq) {              // another install started meanwhile (from SSH)
        shell_eprintf(sh, "man install --clean: another install ran meanwhile: nothing "
                          "removed ('man install --clean' again asks)\n");
        shell_job_failed(sh);
        return job_free(j);
    }
    if (j->stale > asked.n)
        shell_eprintf(sh, "  ... and %u more ('man install --clean' again lists them)\n",
                      j->stale - asked.n);
    asked.card = j->hold;
    // What was typed while the install ran must not answer: the list hadn't been shown.
    if (!shell_in_background(sh))
        shell_ahead_drop(sh);
    // Bound by its number: an answer to an older question removes nothing.
    shell_ask(sh, "Remove these? Type 'yes': ", false, on_clean_answer,
              (void *)(uintptr_t)asked.seq);
    return job_free(j);
}

// A few entries of MAN_DIR a step: a page whose topic the archive didn't have is counted, and
// for --clean listed (the first MAN_CLEAN_MAX). Only "<topic>.txt" names (man_topic_of()).
// Nothing is removed here.
static bool scan_step(shell_t *sh, install_job_t *j, bool cancel) {
    if (cancel) {
        fs_closedir(&j->dir);
        return job_free(j);
    }
    if (files_card_changed(j->hold)) {
        fs_closedir(&j->dir);
        shell_eprintf(sh, "man install: stopped: " FILES_CARD_CHANGED "\n");
        shell_job_failed(sh);
        return job_free(j);
    }
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), MAN_STEP_US, round); round++) {
        if (j->clean && !shell_job_room(sh, MAN_TOPIC_MAX + 48))
            return true;                    // wait for the client to read the list
        char topic[MAN_TOPIC_MAX + 1], name[MAN_NAME_CAP];
        bool end;
        fs_err_t err = next_entry(&j->dir, topic, name, &end);
        if (err != FS_OK) {
            fs_closedir(&j->dir);
            shell_eprintf(sh, "man install: %s: %s (old pages not looked for)\n", MAN_DIR,
                          fs_strerror(err));
            shell_job_failed(sh);
            return job_free(j);
        }
        if (end)
            return scan_end(sh, j);
        if (!topic[0] || topic_kept(j, topic))
            continue;
        if (j->clean && !j->stale)
            shell_eprintf(sh, "pages in " MAN_DIR " not in this archive:\n");
        j->stale++;
        uint32_t h = topic_hash(topic);
        if (j->clean && asked.seq == j->seq && asked.n < MAN_CLEAN_MAX && !was_asked(h)) {
            asked.h[asked.n++] = h;
            shell_eprintf(sh, "  %s\n", topic);
        }
    }
    shell_job_ready(sh);
    return true;
}

// After an install that completed with every page of the archive in place: the old pages are
// looked for, as the job's last phase (true: started). Not after a partial install (a failure,
// a stop, a card change, a skipped page).
static bool scan_start(shell_t *sh, install_job_t *j) {
    fs_err_t err = fs_opendir(&j->dir, &FS_SYSTEM, MAN_DIR);   // the install's own (start_page())
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s (old pages not looked for)\n", MAN_DIR,
                      fs_strerror(err));
        shell_job_failed(sh);
        return false;
    }
    j->phase = PHASE_SCAN;
    return true;
}

static bool install_end(shell_t *sh, install_job_t *j, bool ok) {
    if (ok)
        finish_page(sh, j);
    else
        drop_page(j);                       // cut short: the pages before it stay whole
    if (!ok && j->phase == PHASE_WRITE && j->pages)     // a card error, a re-read gone bad, Ctrl-C
        shell_eprintf(sh, "man install: %u page%s installed before it stopped; the others are the "
                          "old ones ('man install' again installs them all)\n", j->pages,
                      j->pages == 1 ? "" : "s");
    http_close(j->req);
    j->req = NULL;
    if (j->sha_on)
        wc_Sha256Free(&j->sha);
    j->sha_on = false;
    if (j->src_open)
        fs_close(&j->src);                  // --from's file stays on the card (#979)
    j->src_open = false;
    unpack_free(j);
    if (j->big) {                           // what's left (the scan) needs no big buffers
        bigjob_end(j->big);
        j->big = NULL;
    }
    bool complete = ok && j->pages && !j->skipped && !j->failed;
    if (j->kept_open) {
        j->kept_open = false;
        if (!complete) {
            stage_abort(&j->kept);          // only a complete install's archive is kept
        } else {
            fs_err_t err = stage_commit(&j->kept);
            if (err != FS_OK) {
                shell_eprintf(sh, "man install: " MAN_KEPT ": %s (the archive isn't kept)\n",
                              fs_strerror(err));
                shell_job_failed(sh);
            }
        }
    }
    if (complete)                           // the bundle kept before #991: nothing reads it now
        fs_remove(&FS_SYSTEM, MAN_OLD_KEPT);    // (the install's, as start_page() writes)
    if (ok) {
        shell_log_change(sh, "man install: %u page%s installed in " MAN_DIR, j->pages,
                         j->pages == 1 ? "" : "s");
        shell_eprintf(sh, "man install: %u page%s installed in " MAN_DIR "%s\n", j->pages,
                     j->pages == 1 ? "" : "s", j->skipped ? " (some skipped, see above)" : "");
        if (j->pages)
            shell_eprintf(sh, "'man' lists them, 'man <topic>' shows one\n");
        if (complete && scan_start(sh, j))
            return true;
        if (j->clean && !complete)
            shell_eprintf(sh, "man install: not complete: no old pages looked for\n");
    }
    return job_free(j);
}

// A card pulled and put back since the start (#446): the pages and the archive are names on
// another card. Stopped, with nothing more written or removed.
static bool card_changed(shell_t *sh, install_job_t *j) {
    if (!files_card_changed(j->hold))
        return false;
    shell_eprintf(sh, "man install: stopped: " FILES_CARD_CHANGED "\n");
    shell_job_failed(sh);
    return true;
}

// --- the archive: the verify and write passes ----------------------------------------------------

// An entry the archive has, as a page (the archive is untrusted: a whitelist, not `tar x`). NULL
// and its topic in `topic` if it is one; else why not. Only a regular file named <topic>.txt at
// the top level (man_topic_of(): no '/', no "..", nothing but a topic's characters), under
// MAN_PAGE_MAX, each topic once, and at most MAN_KEEP_MAX of them.
static const char *page_entry(const unpack_t *u, const tar_entry_t *e, char *topic, size_t cap,
                              char *kind, size_t kind_cap) {
    if (e->refused)
        return e->refused;
    if (e->kind == TAR_DIR)
        return "directory skipped";
    if (e->kind != TAR_FILE)
        return tar_kind_skipped(e->kind, e->type, kind, kind_cap);
    if (!man_topic_of(e->name, topic, cap))
        return "not <topic>" MAN_EXT " at the top level";
    if (e->size > MAN_PAGE_MAX)
        return "over 64 KB: not a page";
    uint32_t h = topic_hash(topic);
    for (unsigned i = 0; i < u->nseen; i++)
        if (u->seen[i] == h)
            return "a second copy of a page";
    if (u->nseen == MAN_KEEP_MAX)
        return "too many pages";
    return NULL;
}

// An entry skipped, its name as the archive gives it (filtered for the terminal, cut short), or
// where it starts when the parser couldn't take its name.
static void skip(shell_t *sh, install_job_t *j, const tar_entry_t *e, const char *why) {
    if (++j->skipped > MAN_SKIPS_SHOWN)
        return;                             // counted: pass_end() says how many more
    if (!e->name[0]) {
        shell_eprintf(sh, "man install: the entry at byte %llu: %s\n",
                      (unsigned long long)e->offset, why);
        return;
    }
    char shown[64 * 2 + 8];                 // a replaced byte may grow (termtext.h)
    size_t n = strnlen(e->name, 64);
    termtext_t t = TERMTEXT_INIT;
    size_t o = termtext_filter(&t, (const uint8_t *)e->name, n, shown);
    o += termtext_flush(&t, shown + o);
    shown[o] = '\0';
    shell_eprintf(sh, "man install: %s%s: %s\n", shown, e->name[n] ? "..." : "", why);
}

static void entry_start(shell_t *sh, install_job_t *j) {
    unpack_t *u = j->u;
    const tar_entry_t *e = &u->tar.entry;
    char topic[MAN_TOPIC_MAX + 1] = "";     // filled by page_entry() when it returns NULL
    char kind[24];
    u->page = false;
    const char *why = page_entry(u, e, topic, sizeof(topic), kind, sizeof(kind));
    if (why) {
        skip(sh, j, e, why);
        return;
    }
    u->seen[u->nseen++] = topic_hash(topic);
    u->page = true;
    if (j->phase == PHASE_WRITE)
        start_page(sh, j, topic);
}

// The archive, as messages name it: the URL it came from (not its staged name), or --from's file.
static const char *archive_name(const install_job_t *j) {
    if (j->url[0])
        return j->url;
    return j->src_path;
}

// What's wrong with the archive: said, and the install ends (in the verify pass, untouched).
static bool bad_archive(shell_t *sh, install_job_t *j, const char *why) {
    shell_eprintf(sh, "man install: %s: %s%s\n", archive_name(j), why,
                  j->phase == PHASE_VERIFY ? ": nothing installed" : "");
    shell_job_failed(sh);
    j->failed = true;
    return install_end(sh, j, false);
}

// More inflated bytes into u->cur: a decode, or a read of the source. 1: go on; 0: the pass is
// over, the archive whole; -1: the job ended; 2: the decoder isn't that far yet.
static int refill(shell_t *sh, install_job_t *j) {
    unpack_t *u = j->u;
    if (u->in_pos < u->in_len || unz_pending(&u->unz)) {
        const uint8_t *in = (const uint8_t *)j->buf + u->in_pos;
        size_t left = u->in_len - u->in_pos;
        unz_result_t r = unz_feed(&u->unz, &in, &left, u->out, sizeof(u->out), &u->cur_len);
        if (r == UNZ_WAIT)
            return 2;
        u->in_pos = u->in_len - left;
        u->cur = u->out;
        if (u->unz.out_total > MAN_INFLATED_MAX) {
            bad_archive(sh, j, "over 1 MB inflated: not a page archive");
            return -1;
        }
        if (r == UNZ_FAILED && !u->cur_len) {
            bad_archive(sh, j, u->unz.error);
            return -1;
        }
        return 1;
    }
    if (u->unz.error) {                     // after the output made before the error
        bad_archive(sh, j, u->unz.error);
        return -1;
    }
    if (u->eof) {
        if (!unz_finish(&u->unz)) {
            bad_archive(sh, j, u->unz.error);
            return -1;
        }
        if (!u->tar_ended && !tar_finish(&u->tar)) {
            bad_archive(sh, j, u->tar.error);
            return -1;
        }
        return 0;
    }
    size_t br = 0;
    fs_err_t err = man_src_read(&j->src, j->buf, sizeof(j->buf), &br);
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", archive_name(j),
                      fs_strerror(err));
        shell_job_failed(sh);
        install_end(sh, j, false);
        return -1;
    }
    if (j->copying && br)
        keep_write(sh, j, j->buf, br);
    u->eof = br == 0;
    u->in_pos = 0;
    u->in_len = br;
    return 1;
}

// A pass from the archive's first byte.
static void pass_begin(install_job_t *j, install_phase_t phase) {
    unpack_t *u = j->u;
    j->phase = phase;
    u->cur_len = u->in_pos = u->in_len = 0;
    u->eof = u->tar_ended = u->page = false;
    u->nseen = 0;
    tar_init(&u->tar);
}

// A pass read the whole archive. After the verify pass: anything refused, or no page at all,
// ends the install untouched; else the write pass starts over from the first byte.
static bool pass_end(shell_t *sh, install_job_t *j) {
    unpack_t *u = j->u;
    if (j->phase == PHASE_WRITE)
        return install_end(sh, j, !j->failed);
    if (j->skipped) {
        if (j->skipped > MAN_SKIPS_SHOWN)
            shell_eprintf(sh, "man install: ... and %u more refused\n",
                          j->skipped - MAN_SKIPS_SHOWN);
        shell_eprintf(sh, "man install: %s: %u entr%s refused: nothing installed\n",
                      archive_name(j), j->skipped, j->skipped == 1 ? "y" : "ies");
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    if (!u->nseen) {
        shell_eprintf(sh, "man install: %s: no <topic>" MAN_EXT " in it: not a page archive\n",
                      archive_name(j));
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    j->copying = false;                     // the copy is whole now
    fs_err_t err = fs_seek(&j->src, 0);
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", archive_name(j),
                      fs_strerror(err));
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    unz_reset(&u->unz);
    shell_eprintf(sh, "%u page%s checked; installing\n", u->nseen, u->nseen == 1 ? "" : "s");
    pass_begin(j, PHASE_WRITE);
    return true;
}

// The verify or write pass: a buffer at a time, for at most MAN_STEP_US a step (the main loop
// feeds the watchdog between steps, core/wdog.h). False when the job is over.
static bool unpack_step(shell_t *sh, install_job_t *j) {
    unpack_t *u = j->u;
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), MAN_STEP_US, round); round++) {
        if (u->tar_ended)
            u->cur_len = 0;                 // after the tar's end: inflated for the CRC, dropped
        if (!u->cur_len) {
            int r = refill(sh, j);
            if (r < 0)
                return false;
            if (r == 0)
                return pass_end(sh, j);
            if (r == 2) {
                shell_job_wait_event(sh, WAKE_CORE1, shell_now_us() + SHELL_WAIT_MAX_US);
                return true;
            }
            continue;
        }
        switch (tar_feed(&u->tar, &u->cur, &u->cur_len)) {
        case TAR_MORE:
            break;
        case TAR_HEADER:
            entry_start(sh, j);
            if (u->page && tar_entry_done(&u->tar))
                finish_page(sh, j);         // an empty page
            break;
        case TAR_DATA:
            if (u->page && j->phase == PHASE_WRITE) {
                write_text(sh, j, u->tar.data, u->tar.data_len);
                if (tar_entry_done(&u->tar))
                    finish_page(sh, j);
            }
            break;
        case TAR_END:
            u->tar_ended = true;
            break;
        case TAR_ERROR:
            return bad_archive(sh, j, u->tar.error);
        }
        if (j->failed)
            return install_end(sh, j, false);
    }
    shell_job_ready(sh);
    return true;
}

// The passes' memory, once nothing else big is held (the download's TLS is gone): refused when
// it would leave less than HEAP_RESERVE free, as tar does (files/tar.c checks the total free, not
// the largest block; so does this).
static bool unpack_begin(shell_t *sh, install_job_t *j) {
    size_t need = sizeof(unpack_t) + unz_heap_sram();
    bool room = heap_admits(need + HEAP_RESERVE);
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "man install: not enough memory to unpack: needs %u KB and keeps %u KB "
                          "free; %u KB free\n", (unsigned)(need / 1024),
                      (unsigned)(HEAP_RESERVE / 1024), (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return false;
    }
    j->u = heap_zalloc(HEAP_FILES, sizeof(unpack_t));
    if (!j->u || !unz_init(&j->u->unz)) {
        shell_eprintf(sh, "man install: out of memory\n");
        shell_job_failed(sh);
        unpack_free(j);
        return false;
    }
    pass_begin(j, PHASE_VERIFY);
    return true;
}

static bool install_file_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (j->phase == PHASE_SCAN)
        return scan_step(sh, j, cancel);
    if (cancel || card_changed(sh, j))
        return install_end(sh, j, false);
    return unpack_step(sh, j);
}

// Start the job: the archive slot (files/bigjob.h: one big job at a time across the shells), the
// files hold, and an open question voided. False (and j freed) if another shell's job runs.
static bool install_begin(shell_t *sh, install_job_t *j, bool clean) {
    // A second --clean while a question of the first is open would void it (forget_question() just
    // below), and the first's shell would learn it only when it answers: refused, saying who has
    // it (users.md §8.1). Any install voids an open question, as it always has: that one stays
    // safe, its answer then removes nothing.
    static const shell_answer_fn asking[] = {on_clean_answer};
    if (clean && shell_question_taken(sh, "man install --clean", SHELL_QUESTIONS(asking))) {
        heap_release(HEAP_FILES, j);
        return false;
    }
    const char *other = bigjob_try_begin("man install", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "man install: ", other);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return false;
    }
    j->big = shell_job_owner(sh);
    j->clean = clean;
    j->hold = files_hold();
    forget_question();
    j->seq = asked.seq;
    return true;
}

static void install_from(shell_t *sh, const char *arg, bool clean) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "man install --from");
        return;
    }
    char src[sizeof(((install_job_t *)0)->src_path)];
    if (!*arg || !path_resolve(sh->cwd, arg, src, sizeof(src))) {
        shell_eprintf(sh, "usage: man install [--clean] --from <file>\n");
        shell_job_misused(sh);
        return;
    }
    // The file's pages go into /sys with nobody's say but the file's: root looks at what root
    // installs, and reads it from anywhere root can (permissions.md §7).
    if (!sdcard_mount(sh))
        return;
    files_warn_untrusted(sh, "man install --from", src);
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    install_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (!install_begin(sh, j, clean))
        return;
    snprintf(j->src_path, sizeof(j->src_path), "%s", src);
    // Read as root names it (above: --from is root's).
    fs_err_t err = asdir_check(files_cred(sh), sh->cwd, arg, j->src_path);
    if (err == FS_OK)
        err = fs_open(&j->src, files_cred(sh), j->src_path, FS_O_READ);
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", j->src_path,
                      fs_strerror(err));
        shell_job_failed(sh);
        job_free(j);
        return;
    }
    j->src_open = true;
    // The cap a download has, for the same reason: gzip may be endless zeros or empty members,
    // which inflate to nothing and would stream into the stage of MAN_KEPT for as long as it
    // lasts.
    if (fs_size(&j->src) > MAN_ARCHIVE_MAX) {
        shell_eprintf(sh, "man install: %s: over %u KB: not a page archive: nothing installed\n",
                      j->src_path, MAN_ARCHIVE_MAX / 1024);
        shell_job_failed(sh);
        fs_close(&j->src);
        job_free(j);
        return;
    }
    if (!unpack_begin(sh, j)) {
        fs_close(&j->src);
        job_free(j);
        return;
    }
    shell_eprintf(sh, "checking %s\n", j->src_path);
    if (strcmp(j->src_path, MAN_KEPT) != 0) {      // a reinstall from the kept copy keeps it
        j->copying = true;
        if (!keep_open(sh, j))
            j->copying = false;
    }
    shell_run_job(sh, install_file_step, j);
}

// The SHA-256 of man/pages.tar.gz at the commit this firmware was built from, which is where the
// download comes from (cmake/bundle_hashes.cmake). Weak, so a host test can serve archives of
// its own.
__attribute__((weak)) const uint8_t *man_archive_sha256(void) {
    static const uint8_t hash[WC_SHA256_DIGEST_SIZE] = SOS_MAN_ARCHIVE_SHA256;
    return hash;
}

// What was gathered of the download, into the stage and the hash. False: that is said, and it ends.
static bool download_write(shell_t *sh, install_job_t *j) {
    size_t n = j->have;
    j->have = 0;
    if (n && !keep_write(sh, j, j->buf, n)) {
        shell_eprintf(sh, "man install: nothing installed\n");
        shell_job_failed(sh);
        return false;
    }
    wc_Sha256Update(&j->sha, (const byte *)j->buf, (word32)n);
    return true;
}

// The download is complete in the stage: the connection closes, then, if it is the archive of
// this firmware's commit byte for byte, the passes read the staged file.
static bool download_done(shell_t *sh, install_job_t *j) {
    http_close(j->req);
    j->req = NULL;
    if (!download_write(sh, j))
        return install_end(sh, j, false);
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    bool same = wc_Sha256Final(&j->sha, digest) == 0 &&
                !memcmp(digest, man_archive_sha256(), sizeof(digest));
    if (!same) {
        shell_eprintf(sh, "man install: %s: not this firmware's page archive (its SHA-256 "
                          "differs): nothing installed\n", j->url);
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    fs_err_t err = stage_close(&j->kept);    // (removes the staged file if it fails)
    if (err != FS_OK) {
        j->kept_open = false;
        shell_eprintf(sh, "man install: writing " MAN_KEPT ": %s: nothing installed\n",
                      fs_strerror(err));
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    stage_new_path(&j->kept, j->src_path, sizeof(j->src_path));
    // The install's own download, staged as FS_SYSTEM (keep_open()): read the same way.
    err = fs_open(&j->src, &FS_SYSTEM, j->src_path, FS_O_READ);
    if (err != FS_OK) {
        shell_eprintf(sh, "man install: %s: %s\n", j->src_path, fs_strerror(err));
        shell_job_failed(sh);
        return install_end(sh, j, false);
    }
    j->src_open = true;
    if (!unpack_begin(sh, j))
        return install_end(sh, j, false);
    shell_eprintf(sh, "downloaded %u KB; checking\n", (unsigned)((j->got + 1023) / 1024));
    return true;
}

// The download: the body into the stage of MAN_KEPT, nothing else written.
static bool download_step(shell_t *sh, install_job_t *j) {
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), MAN_STEP_US, round); round++) {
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
        int n = http_read(j->req, j->buf + j->have, sizeof(j->buf) - j->have);
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE) {
                shell_eprintf(sh, "man install: %s: %s\n", j->url, http_error(j->req));
                shell_job_failed(sh);
                return install_end(sh, j, false);
            }
            return download_done(sh, j);
        }
        if (n == 0)
            return true;                    // nothing more yet
        j->got += (uint32_t)n;
        if (j->got > MAN_ARCHIVE_MAX) {     // not the page archive (#498, F177)
            shell_eprintf(sh, "man install: %s: over %u KB: not the page archive\n", j->url,
                          MAN_ARCHIVE_MAX / 1024);
            shell_job_failed(sh);
            return install_end(sh, j, false);
        }
        j->have += (size_t)n;
        if (j->have == sizeof(j->buf) && !download_write(sh, j))
            return install_end(sh, j, false);
    }
    return true;
}

static bool install_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (j->phase == PHASE_SCAN)
        return scan_step(sh, j, cancel);
    if (cancel || card_changed(sh, j))
        return install_end(sh, j, false);
    if (j->phase == PHASE_DOWNLOAD)
        return download_step(sh, j);
    return unpack_step(sh, j);
}

static void install(shell_t *sh, bool clean) {
    if (!sdcard_mount(sh))
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    install_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (!archive_url(j->url, sizeof(j->url))) {
        no_pages_for_this_build(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    if (!install_begin(sh, j, clean))
        return;
    if (!keep_open(sh, j)) {                // nowhere to put the download
        shell_eprintf(sh, "man install: nothing installed\n");
        shell_job_failed(sh);
        job_free(j);
        return;
    }
    if (wc_InitSha256(&j->sha) != 0) {
        shell_eprintf(sh, "man install: SHA-256 failed to start: nothing installed\n");
        shell_job_failed(sh);
        stage_abort(&j->kept);
        job_free(j);
        return;
    }
    j->sha_on = true;
    http_opts_t o = { .method = "GET", .url = j->url, .root = shell_is_root(sh) };
    const char *err;
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "man install: %s\n", err);
        shell_job_failed(sh);
        stage_abort(&j->kept);
        wc_Sha256Free(&j->sha);
        job_free(j);
        return;
    }
    j->phase = PHASE_DOWNLOAD;
    shell_run_job(sh, install_step, j);
}

// From here to the topics for Tab: what shows pages. Left out where that is a program's (shell/byname.h).
#if !SOS_HAVE_PROGRAMS_ONLY
// No pages on the card: offer the download.
static void on_install_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (answer && (!strcasecmp(answer, "y") || !strcasecmp(answer, "yes"))) {
        install(sh, false);
    } else {
        how_to_install(sh);
        shell_job_failed(sh);
    }
}

static void offer_install(shell_t *sh) {
    if (shell_output_piped(sh)) {           // `man x | head`: no question in a pipeline
        how_to_install(sh);
        shell_job_failed(sh);
        return;
    }
    char url[128];
    if (!archive_url(url, sizeof(url))) {    // nothing to download for this build
        how_to_install(sh);
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "No manual pages on the card. Download them from GitHub?\n  %s\n", url);
    shell_ask(sh, "Download now? [y/N] ", false, on_install_answer, NULL);
}

// --- the listing ---------------------------------------------------------------------------------

typedef struct {
    fs_dir_t dir;
    bool dir_open;
    bool local;                             // the user's own pages now, MAN_USER_DIR (#979)
    bool titled;                            // the list's heading is out
    unsigned count, next, more;             // names held, the next one shown, pages with no room
    unsigned used;                          // of `names`
    uint16_t at[MAN_PAGES_MAX];             // the names by name: where each starts in `names`
    char names[MAN_NAMES_BYTES];
    char head[MAN_HEAD_BYTES + 1];
    char desc[MAN_DESC_MAX * 2 + 8];        // filtered: a replaced byte may grow to '.'
    fs_file_t f;
    files_hold_t hold;              // the files hold (files.h), given back at the end
} list_job_t;

_Static_assert(MAN_PAGES_MAX >= MAN_KEEP_MAX, "an archive of the most pages fits the list, unless their names are long");

// A name into its place among those held. A directory has few, and an insertion moves 2 bytes each.
static void list_add(list_job_t *j, const char *name) {
    size_t n = strlen(name) + 1;
    if (j->count == MAN_PAGES_MAX || n > sizeof(j->names) - j->used) {
        j->more++;
        return;
    }
    memcpy(j->names + j->used, name, n);
    unsigned i = j->count++;
    for (; i && strcmp(j->names + j->at[i - 1], name) > 0; i--)
        j->at[i] = j->at[i - 1];
    j->at[i] = (uint16_t)j->used;
    j->used += (unsigned)n;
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
        fs_closedir(&j->dir);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// The next directory: the user's own pages after the installed ones. False when there is none.
static bool list_next_dir(shell_t *sh, list_job_t *j) {
    if (j->local || fs_opendir(&j->dir, files_cred(sh), MAN_USER_DIR) != FS_OK)
        return false;
    j->dir_open = j->local = true;
    j->count = j->next = j->more = j->used = 0;
    return true;
}

// One directory after the other: its names (phase 1), then a line for each (phase 2).
static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    if (cancel)
        return list_done(sh, j);
    if (j->dir_open) {                      // phase 1: 16 entries per pass
        for (int i = 0; i < 16; i++) {
            char topic[MAN_TOPIC_MAX + 1], name[MAN_NAME_CAP];      // the pages Tab offers
            bool end;
            fs_err_t err = next_entry(&j->dir, topic, name, &end);
            if (err != FS_OK) {
                shell_eprintf(sh, "man: %s\n", fs_strerror(err));
                shell_job_failed(sh);
                return list_done(sh, j);
            }
            if (end) {
                fs_closedir(&j->dir);
                j->dir_open = false;
                if (j->count && !j->titled) {
                    j->titled = true;
                    shell_printf(sh, "manual pages ('man <topic>' shows one; in it, q quits, h lists the keys):\n");
                }
                if (j->count && j->local)
                    shell_printf(sh, "local pages (" MAN_USER_DIR "):\n");
                break;
            }
            if (topic[0])
                list_add(j, topic);
        }
        shell_job_ready(sh);
        return true;
    }
    // Phase 2: a line per page.
    for (int i = 0; i < MAN_PER_PASS; i++) {
        if (!shell_job_room(sh, MAN_LIST_LINE))
            return true;                    // wait for the client to read
        if (j->next == j->count) {
            if (j->more)
                shell_eprintf(sh, "... and %u more: only %u are listed\n", j->more, j->count);
            if (list_next_dir(sh, j))
                break;
            if (!j->titled)                 // (have_pages() saw some: gone meanwhile)
                how_to_install(sh);
            return list_done(sh, j);
        }
        const char *name = j->names + j->at[j->next++];
        char path[sizeof(MAN_USER_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
        page_path(path, sizeof(path), j->local ? MAN_USER_DIR : MAN_DIR, name);
        size_t got = 0;
        if (fs_open(&j->f, files_cred(sh), path, FS_O_READ) == FS_OK) {
            fs_read(&j->f, j->head, MAN_HEAD_BYTES, &got);
            fs_close(&j->f);
        }
        shell_printf(sh, "  %-*s %s\n", 12, name, describe(j, name, got));
    }
    shell_job_ready(sh);
    return true;
}

static void list_pages(shell_t *sh) {
    if (!sdcard_mount(sh))
        return;
    bool installed = have_pages(sh, MAN_DIR);
    if (!installed && !have_pages(sh, MAN_USER_DIR)) {
        offer_install(sh);
        return;
    }
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    list_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "man: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    // Only the user's own pages: phase 1 starts in MAN_USER_DIR.
    const char *first = installed ? MAN_DIR : MAN_USER_DIR;
    fs_err_t err = fs_opendir(&j->dir, files_cred(sh), first);
    if (err != FS_OK) {
        shell_eprintf(sh, "man: %s: %s\n", first, fs_strerror(err));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->dir_open = true;
    j->local = !installed;
    j->hold = files_hold();
    shell_run_job(sh, list_step, j);
}

// --- a page --------------------------------------------------------------------------------------

// What is at `path`, as `sh` asks: FS_OK, and in *page whether it is a file with something in
// it. Not inlined: the fs_stat_t (296 bytes) is on this frame only, not on show_page()'s under
// have_pages() and the pager.
static __attribute__((noinline)) fs_err_t page_at(shell_t *sh, const char *path, bool *page) {
    fs_stat_t st;
    fs_err_t err = fs_stat(files_cred(sh), path, &st);
    *page = err == FS_OK && st.kind == FS_KIND_FILE && st.size != 0;
    return err;
}

// No such page there: the file is missing, or a directory on the way (or a file where one goes).
static bool no_page(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// The page for `topic`: the installed one in /sys/man, else the user's own in /var/man (#979).
static void show_page(shell_t *sh, const char *topic) {
    char path[sizeof(MAN_USER_DIR) + MAN_TOPIC_MAX + sizeof(MAN_EXT)];
    page_path(path, sizeof(path), MAN_DIR, topic);
    if (!sdcard_mount(sh))
        return;
    bool page;
    fs_err_t err = page_at(sh, path, &page);
    if (no_page(err)) {
        page_path(path, sizeof(path), MAN_USER_DIR, topic);
        err = page_at(sh, path, &page);
    }
    if (no_page(err)) {
        if (!have_pages(sh, MAN_DIR) && !have_pages(sh, MAN_USER_DIR)) {
            offer_install(sh);
            return;
        }
        shell_eprintf(sh, "man: no page for '%s' ('man' lists the pages, 'help' the commands)\n",
                     topic);
        shell_job_failed(sh);
        return;
    }
    if (err != FS_OK) {
        shell_eprintf(sh, "man: %s: %s\n", path, fs_strerror(err));
        shell_job_failed(sh);
        return;
    }
    if (!page) {                            // a directory, or empty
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

#endif // !SOS_HAVE_PROGRAMS_ONLY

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
    shell_eprintf(sh, "       man install [--clean] --from <file>   install an archive on the "
                      "card (console)\n"
                      "       --clean: then remove the pages the archive doesn't have, after a "
                      "question (console)\n");
    shell_job_misused(sh);
}

void man_command(shell_t *sh, char *args) {
#if SOS_HAVE_PROGRAMS_ONLY              // only `man install` gets here (byname_passed_on())
    if (!args) {
        install_usage(sh);
        return;
    }
#else
    if (!args || !*args) {
        list_pages(sh);
        return;
    }
#endif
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
        if (clean && !shell_is_root(sh)) {  // it removes pages from /sys
            shell_eprintf(sh, "man install: --clean needs root: installing without it\n");
            clean = false;
        }
        if (from)
            install_from(sh, file, clean);
        else
            install(sh, clean);
        return;
    }
#if SOS_HAVE_PROGRAMS_ONLY
    install_usage(sh);
#else
    if (strchr(args, ' ') || !man_topic_ok(args)) {
        install_usage(sh);
        return;
    }
    show_page(sh, strcmp(args, "less") ? args : "more");     // `less` is `more` (#989)
#endif
}
