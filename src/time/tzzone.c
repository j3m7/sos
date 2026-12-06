// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "time/tzzone.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

#include "pico/stdlib.h"

#include "ff.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/repo_url.h"
#include "core/settings.h"
#include "core/version.h"
#include "files/files.h"
#include "files/path.h"
#include "files/stage.h"
#include "files/sdcard.h"
#if SOS_HAVE_ARCHIVE
#include "files/gz.h"
#endif
#if SOS_HAVE_HTTP
#include "net/http.h"
#endif
#if SOS_HAVE_HTTP && SOS_HAVE_ARCHIVE
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "sos_bundle_hashes.h"      // generated: cmake/bundle_hashes.cmake
#endif
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/tzbundle.h"
#include "time/tzrule.h"

#define TZZONE_PATH     "tz/zones.bundle.gz"        // in the repository, at the firmware's
                                                    // commit (core/repo_url.h, #498): the bundle
                                                    // gzipped (#994), inflated onto the card
// How to install the bundle when there's none to download for this firmware (one eprintf: at
// most 255 bytes).
#define TZZONE_FROM_HINT                                                                       \
    "put the bundle on the card (tools/tz-install.sh) and run 'time zone install --from "      \
    "<file>' on the console\n"
#define TZZONE_SIZE_MAX (64 * 1024)                 // the bundle is about 17 KB
#define TZZONE_SIZE_TEXT "64 KB"                    // TZZONE_SIZE_MAX, in messages
#define TZZONE_GZ_MAX   (16 * 1024)                 // gzipped, it is about 5 KB
#define TZZONE_STEP_US  20000                       // most of a main-loop pass a job takes
#define TZZONE_LIST_LINE (TZBUNDLE_LINE_MAX + 8)    // a listing line: "  name  rule\r\n"

static bool read_fil(void *ctx, char *buf, size_t cap) {
    return f_gets(buf, (int)cap, ctx) != NULL;
}

// A file bigger than any bundle install takes isn't one: it is never read, so a few MB put on the
// card can't hold core 0 past the watchdog in one synchronous pass (#896). Every read bounded by
// it reads at most TZZONE_SIZE_MAX bytes, a line with no newline included.
static bool too_big(FIL *f) {
    return f_size(f) > TZZONE_SIZE_MAX;
}

// Look name up in the bundle at path (the card mounted). FR_OK unless the file can't be opened;
// one too big for a bundle is TZBUNDLE_NOT_A_BUNDLE.
static FRESULT look_up(const char *path, const char *name, tzbundle_result_t *res,
                       tzbundle_find_t *out) {
    FIL f;
    FRESULT fr = f_open(&f, path, FA_READ);
    if (fr != FR_OK)
        return fr;
    if (too_big(&f)) {
        memset(out, 0, sizeof(*out));       // nothing read: no zones, no lines
        *res = TZBUNDLE_NOT_A_BUNDLE;
    } else {
        *res = tzbundle_find(read_fil, &f, name, out);
    }
    f_close(&f);
    return FR_OK;
}

static int64_t now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

void tzzone_print_local(shell_t *sh, int64_t t) {
    const sos_config_t *c = settings();
    if (!c->tz_name[0])
        return;
    tzrule_t r;
    const char *why = "";
    if (!tzrule_parse(c->tz_rule, &r, &why)) {
        shell_printf(sh, "local:  the saved rule for %s isn't usable (%s): 'time zone %s' again\n",
                     c->tz_name, why, c->tz_name);
        return;
    }
    tzrule_local_t l = tzrule_at(&r, t);
    char when[24], off[10];
    timeconv_format(t + l.offset, when, sizeof(when));
    tzrule_format_offset(l.offset, off, sizeof(off));
    shell_printf(sh, "local:  %s %s (UTC%s, %s)\n", when, l.abbr, off, c->tz_name);
}

static void print_local_now(shell_t *sh) {
    if (timesync_clock_set())
        tzzone_print_local(sh, now_s());
    else
        shell_printf(sh, "local:  the clock isn't set ('time sync' sets it)\n");
}

// --- showing and setting ------------------------------------------------------------------------

static void show(shell_t *sh) {
    const sos_config_t *c = settings();
    if (c->tz_name[0]) {
        shell_printf(sh, "zone:   %s\nrule:   %s\n", c->tz_name, c->tz_rule);
        print_local_now(sh);
    } else {
        shell_printf(sh, "zone:   UTC (none set; 'time zone list' lists them, "
                         "'time zone <name>' sets one)\n");
    }
    tzbundle_find_t f;
    tzbundle_result_t res = TZBUNDLE_NOT_A_BUNDLE;
    if (!sdcard_mount(NULL)) {
        shell_printf(sh, "bundle: no card to read it from\n");
        return;
    }
    if (look_up(TZZONE_BUNDLE, c->tz_name[0] ? c->tz_name : "UTC", &res, &f) != FR_OK) {
        shell_printf(sh, "bundle: none on the card ('time zone install' downloads it)\n");
        return;
    }
    if (res == TZBUNDLE_NOT_A_BUNDLE) {
        shell_printf(sh, "bundle: " TZZONE_BUNDLE " isn't one ('time zone install' replaces it)\n");
        return;
    }
    shell_printf(sh, "bundle: tzdata %s on the card\n", f.version);
    if (!c->tz_name[0])
        return;
    if (res == TZBUNDLE_NOT_FOUND)
        shell_printf(sh, "        it has no zone %s; the saved rule stays in use\n", c->tz_name);
    else if (strcmp(f.rule, c->tz_rule))
        shell_printf(sh, "        its rule for %s is %s: the saved one may be stale, and "
                         "'time zone %s' takes the card's\n", c->tz_name, f.rule, c->tz_name);
}

static void set(shell_t *sh, const char *name) {
    if (!shell_require_admin(sh))
        return;
    if (!sdcard_mount(sh)) {
        shell_eprintf(sh, "not changed: the zones are read from the card\n");
        shell_job_failed(sh);
        return;
    }
    tzbundle_find_t f;
    tzbundle_result_t res = TZBUNDLE_NOT_A_BUNDLE;
    if (look_up(TZZONE_BUNDLE, name, &res, &f) != FR_OK) {
        shell_eprintf(sh, "not changed: no zone bundle on the card ('time zone install' downloads "
                          "it; or tools/tz-install.sh <host>, then 'time zone install --from "
                          CARD_INBOX "/zones.bundle' on the console)\n");
        shell_job_failed(sh);
        return;
    }
    if (res == TZBUNDLE_NOT_A_BUNDLE) {
        shell_eprintf(sh, "not changed: " TZZONE_BUNDLE " isn't a zone bundle "
                          "('time zone install' replaces it)\n");
        shell_job_failed(sh);
        return;
    }
    if (res == TZBUNDLE_NOT_FOUND) {
        shell_eprintf(sh, "not changed: no zone %s in the card's bundle (tzdata %s)\n", name,
                      f.version);
        shell_job_failed(sh);
        if (f.near_count) {
            shell_eprintf(sh, "did you mean");
            for (unsigned i = 0; i < f.near_count; i++)
                shell_eprintf(sh, "%s %s", i ? "," : "", f.near[i]);
            shell_eprintf(sh, "?\n");
        } else {
            shell_eprintf(sh, "'time zone list [<prefix>]' lists them\n");
        }
        return;
    }
    sos_config_t *c = settings();
    snprintf(c->tz_name, sizeof(c->tz_name), "%s", f.name);
    snprintf(c->tz_rule, sizeof(c->tz_rule), "%s", f.rule);
    shell_save_settings(sh);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: time zone %s (%s, tzdata %s)", c->tz_name,
            c->tz_rule, f.version);
    shell_printf(sh, "zone:   %s\nrule:   %s (tzdata %s)\n", c->tz_name, c->tz_rule, f.version);
    print_local_now(sh);
}

static void clear(shell_t *sh) {
    if (!shell_require_admin(sh))
        return;
    sos_config_t *c = settings();
    c->tz_name[0] = '\0';
    c->tz_rule[0] = '\0';
    shell_save_settings(sh);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: time zone UTC");
    shell_printf(sh, "zone:   UTC\n");
}

// --- the listing --------------------------------------------------------------------------------

typedef struct {
    FIL f;
    tzbundle_lines_t lines;
    char prefix[TZBUNDLE_NAME_MAX + 1];
    char line[TZBUNDLE_READ_MAX];
    unsigned shown;
    files_hold_t hold;              // the files hold (files.h), given back at the end
} list_job_t;

static bool list_end(list_job_t *j) {
    f_close(&j->f);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    if (cancel)
        return list_end(j);
    for (int i = 0; i < 16; i++) {
        if (shell_write_space(sh) < TZZONE_LIST_LINE)
            return true;                    // wait for the client to read
        bool too_long;
        if (!tzbundle_next_line(&j->lines, j->line, &too_long)) {
            if (!j->shown)
                shell_eprintf(sh, "no zone starts with %s\n", j->prefix);
            return list_end(j);
        }
        char *name, *rule;
        if (!too_long && tzbundle_split(j->line, &name, &rule) &&
            tzbundle_has_prefix(name, j->prefix)) {
            shell_printf(sh, "  %-32s %s\n", name, rule);
            j->shown++;
        }
    }
    return true;
}

static void list(shell_t *sh, const char *prefix) {
    if (strlen(prefix) > TZBUNDLE_NAME_MAX) {
        shell_eprintf(sh, "no zone starts with that\n");
        return;
    }
    if (!sdcard_mount(sh))
        return;
    list_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "time zone: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    strcpy(j->prefix, prefix);
    FRESULT fr = f_open(&j->f, TZZONE_BUNDLE, FA_READ);
    char version[TZBUNDLE_VERSION_MAX + 1];
    bool too_long = false;
    j->lines = (tzbundle_lines_t){.read = read_fil, .ctx = &j->f};
    if (fr != FR_OK) {
        shell_eprintf(sh, "no zone bundle on the card ('time zone install' downloads it)\n");
        shell_job_failed(sh);
    } else if (too_big(&j->f) || !tzbundle_next_line(&j->lines, j->line, &too_long) || too_long ||
               !tzbundle_version(j->line, version)) {
        shell_eprintf(sh, TZZONE_BUNDLE " isn't a zone bundle ('time zone install' replaces it)\n");
        shell_job_failed(sh);
        f_close(&j->f);
    } else {
        shell_printf(sh, "zones in tzdata %s ('time zone <name>' sets one):\n", version);
        j->hold = files_hold();
        shell_run_job(sh, list_step, j);
        return;
    }
    heap_release(HEAP_FILES, j);
}

// --- installing ---------------------------------------------------------------------------------

// A complete bundle is staged in `st` (a download, or a copy of a file given with --from;
// files/stage.h): check it is a bundle, every line of it a zone, and put it in place. Then say
// what it means for the zone set. False (said, and the staged copy removed) if it isn't put in
// place: the card's bundle is then as it was, as it is after a power cut at any point.
// noinline: without HTTP, install_from() is its only caller, and an optimised build inlines it,
// putting its tzbundle_find_t on the same frame as install_from()'s (1720 bytes, over the
// -Wstack-usage limit in the Release offline and pico2 builds, #658).
static __attribute__((noinline)) bool put_new_in_place(shell_t *sh, stage_t *st) {
    tzbundle_find_t f;
    tzbundle_result_t res = TZBUNDLE_NOT_A_BUNDLE;
    char staged[STAGE_PATH_MAX];
    FRESULT fr = stage_close(st);
    stage_new_path(st, staged, sizeof(staged));
    if (fr == FR_OK)
        fr = look_up(staged, "", &res, &f);         // no zone is called "": reads it all
    if (fr != FR_OK || res == TZBUNDLE_NOT_A_BUNDLE || f.skipped || !f.zones) {
        if (fr != FR_OK) {
            shell_eprintf(sh, "time zone install: %s: %s\n", staged, files_error(fr));
            shell_job_failed(sh);
        } else {
            shell_eprintf(sh, "time zone install: what came isn't a zone bundle (%u zones, %u "
                              "other lines); the card's is unchanged\n", f.zones, f.skipped);
            shell_job_failed(sh);
        }
        stage_abort(st);
        return false;
    }
    if ((fr = (FRESULT)files_make_dirs(TZZONE_DIR, true)) == FR_OK)
        fr = stage_commit(st);
    if (fr != FR_OK) {
        shell_eprintf(sh, "time zone install: " TZZONE_BUNDLE ": %s\n", files_error(fr));
        shell_job_failed(sh);
        stage_abort(st);
        return false;
    }
    shell_eprintf(sh, "time zone install: tzdata %s, %u zones, in " TZZONE_BUNDLE "\n", f.version,
                  f.zones);
    const sos_config_t *c = settings();
    if (!c->tz_name[0]) {
        shell_eprintf(sh, "'time zone list' lists them, 'time zone <name>' sets one\n");
    } else if (look_up(TZZONE_BUNDLE, c->tz_name, &res, &f) != FR_OK ||
               res == TZBUNDLE_NOT_A_BUNDLE) {
        shell_eprintf(sh, "couldn't read it back to check %s's rule\n", c->tz_name);
    } else if (res == TZBUNDLE_NOT_FOUND) {
        shell_eprintf(sh, "it has no zone %s; the saved rule stays in use\n", c->tz_name);
    } else if (!strcmp(f.rule, c->tz_rule)) {
        shell_eprintf(sh, "the rule for %s is unchanged\n", c->tz_name);
    } else {
        shell_eprintf(sh, "the rule for %s is now %s (saved: %s); 'time zone %s' on the console "
                          "takes it\n", c->tz_name, f.rule, c->tz_rule, c->tz_name);
    }
    return true;
}

#if SOS_HAVE_ARCHIVE
// A gzipped bundle, whole in memory (gz, len bytes; a download, or a file given with --from):
// inflate it into the stage `st` (open), at most TZZONE_SIZE_MAX bytes, in one go (about 17 KB
// today). zlib's decoder is taken only if it leaves HEAP_RESERVE free, as tar and man install do
// (the total free, not the largest block). False (said; the caller aborts the stage) if there
// isn't the memory, `what` isn't gzip or is damaged, it inflates past the cap, or a write fails.
static bool inflate_into(shell_t *sh, const char *what, const uint8_t *gz, size_t len,
                         stage_t *st) {
    bool room = heap_admits(GZ_HEAP + HEAP_RESERVE);    // the directory tables give way (#1008)
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "time zone install: not enough memory to unpack: needs %u KB and keeps "
                          "%u KB free; %u KB free\n", (unsigned)(GZ_HEAP / 1024),
                      (unsigned)(HEAP_RESERVE / 1024), (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return false;
    }
    // On the heap: the decoder must not move (zlib keeps its address), and with the output
    // buffer it is over the frame limit.
    struct {
        gz_t gz;
        uint8_t out[1024];
    } *w = heap_zalloc(HEAP_FILES, sizeof(*w));
    if (!w || !gz_init(&w->gz)) {
        shell_eprintf(sh, "time zone install: out of memory\n");
        shell_job_failed(sh);
        if (w)
            gz_end(&w->gz);
        heap_release(HEAP_FILES, w);
        return false;
    }
    const char *bad = NULL;                 // why it isn't a bundle
    FRESULT fr = FR_OK;
    size_t total = 0;
    while (!bad && fr == FR_OK) {
        size_t made = 0, before = len;
        if (!gz_feed(&w->gz, &gz, &len, w->out, sizeof(w->out), &made)) {
            bad = w->gz.error;
            break;
        }
        if ((total += made) > TZZONE_SIZE_MAX) {
            bad = "over " TZZONE_SIZE_TEXT " unpacked";
            break;
        }
        UINT wrote = 0;
        if (made && (fr = f_write(&st->f, w->out, (UINT)made, &wrote)) == FR_OK &&
            wrote != (UINT)made)
            fr = FILES_FULL;                // card full
        if (!len && !gz_pending(&w->gz))
            break;
        if (!made && len == before)         // no progress (not expected): stop, don't spin
            bad = "the decoder stalled";
    }
    if (!bad && fr == FR_OK && !gz_finish(&w->gz))
        bad = w->gz.error;
    if (bad) {
        shell_eprintf(sh, "time zone install: %s: not a zone bundle (%s); the card's is "
                          "unchanged\n", what, bad);
        shell_job_failed(sh);
    } else if (fr != FR_OK) {
        shell_eprintf(sh, "time zone install: staging " TZZONE_BUNDLE ": %s\n", files_error(fr));
        shell_job_failed(sh);
    }
    gz_end(&w->gz);
    heap_release(HEAP_FILES, w);
    return !bad && fr == FR_OK;
}
#endif

// `time zone install --from <file>` (console only: the only shell that may name the source of a
// /sys file, docs/design/fs-layout.md §3.1): a bundle someone put on the card, as
// tools/tz-install.sh does into /var/inbox, plain or gzipped (zones.bundle.gz, what the download
// is; told apart by gzip's first two bytes). It is copied (or inflated) into /sys/tmp (staged),
// checked as a download is, and the file given is removed once the bundle is in place. A --from
// file isn't checked against the firmware's hash: it is whatever the console's user put there.
static void install_from(shell_t *sh, const char *arg) {
    if (!sh->io->admin) {
        shell_eprintf(sh, "time zone install --from: console only (it names the source of the "
                          "bundle)\n");
        shell_job_failed(sh);
        return;
    }
    char src[256];
    if (!*arg || !path_resolve(sh->cwd, arg, src, sizeof(src))) {
        shell_eprintf(sh, "usage: time zone install --from <file>\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    FILINFO fi;
    FRESULT fr = f_stat(src, &fi);
    if (fr == FR_OK && (fi.fattrib & AM_DIR))
        fr = FR_NO_FILE;
    if (fr == FR_OK && fi.fsize > TZZONE_SIZE_MAX) {
        shell_eprintf(sh, "time zone install: %s: over " TZZONE_SIZE_TEXT ": not a zone bundle\n",
                      src);
        shell_job_failed(sh);
        return;
    }
    // On the heap, not the stack: the FIL, the stage and the buffer are over the frame limit.
    struct {
        FIL in;
        stage_t out;
        char buf[1024];
    } *c = fr == FR_OK ? heap_alloc(HEAP_FILES, sizeof(*c)) : NULL;
    if (fr == FR_OK && !c) {
        shell_eprintf(sh, "time zone install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    bool in_open = false, staged = false;
    UINT got = 0;
    if (fr == FR_OK && (fr = f_open(&c->in, src, FA_READ)) == FR_OK) {
        in_open = true;
        fr = f_read(&c->in, c->buf, sizeof(c->buf), &got);
    }
    // gzip's first two bytes. A plain bundle never starts with 0x1f: its first line is its
    // version line ("# tzdata ...", time/tzbundle.h).
    bool gzipped = got >= 2 && (uint8_t)c->buf[0] == 0x1f && (uint8_t)c->buf[1] == 0x8b;
    if (fr != FR_OK) {
        shell_eprintf(sh, "time zone install: %s: %s\n", src, files_error(fr));
        shell_job_failed(sh);
    } else if (gzipped && !SOS_HAVE_ARCHIVE) {
        shell_eprintf(sh, "time zone install: %s is gzipped, and this build has no gzip: gunzip "
                          "it on a computer, or copy tz/zones.bundle instead\n", src);
        shell_job_failed(sh);
        fr = FR_INVALID_OBJECT;
    } else if (gzipped && fi.fsize > TZZONE_GZ_MAX) {
        shell_eprintf(sh, "time zone install: %s: over %u KB gzipped: not a zone bundle\n", src,
                      TZZONE_GZ_MAX / 1024);
        shell_job_failed(sh);
        fr = FR_INVALID_OBJECT;
    } else if ((fr = stage_open(&c->out, TZZONE_BUNDLE)) != FR_OK) {
        shell_eprintf(sh, "time zone install: staging " TZZONE_BUNDLE ": %s\n", files_error(fr));
        shell_job_failed(sh);
    } else {
        staged = true;
    }
#if SOS_HAVE_ARCHIVE
    if (staged && gzipped) {
        // The whole file in memory, then inflated as a download is: it is at most TZZONE_GZ_MAX.
        uint8_t *gz = heap_alloc_reserved(HEAP_FILES, (size_t)fi.fsize);
        UINT more = 0;
        if (!gz) {
            shell_eprintf(sh, "time zone install: out of memory\n");
            shell_job_failed(sh);
            fr = FR_NOT_ENOUGH_CORE;
        } else {
            memcpy(gz, c->buf, got);
            if (got < fi.fsize)
                fr = f_read(&c->in, gz + got, (UINT)fi.fsize - got, &more);
            if (fr != FR_OK) {
                shell_eprintf(sh, "time zone install: %s: %s\n", src, files_error(fr));
                shell_job_failed(sh);
            } else if (!inflate_into(sh, src, gz, got + more, &c->out)) {
                fr = FR_INVALID_OBJECT;
            }
        }
        heap_release(HEAP_FILES, gz);
        if (fr != FR_OK)
            stage_abort(&c->out);
        staged = false;
    }
#endif
    if (staged) {
        for (;;) {                          // a plain bundle: copied, its first block read already
            UINT wrote = 0;
            if (!got)
                break;
            fr = f_write(&c->out.f, c->buf, got, &wrote);
            if (fr == FR_OK && wrote != got)
                fr = FILES_FULL;            // card full
            if (fr == FR_OK)
                fr = f_read(&c->in, c->buf, sizeof(c->buf), &got);
            if (fr != FR_OK)
                break;
        }
        if (fr != FR_OK) {
            shell_eprintf(sh, "time zone install: copying %s: %s\n", src, files_error(fr));
            shell_job_failed(sh);
            stage_abort(&c->out);
        }
    }
    if (in_open)
        f_close(&c->in);
    bool placed = fr == FR_OK && put_new_in_place(sh, &c->out);
    if (c)
        heap_release(HEAP_FILES, c);
    if (placed && strcasecmp(src, TZZONE_BUNDLE) != 0 && f_unlink(src) == FR_OK)
        shell_eprintf(sh, "removed %s\n", src);
}

#if SOS_HAVE_HTTP && SOS_HAVE_ARCHIVE

typedef struct {
    http_req_t *req;
    bool shown;                             // the status line was handled
    char url[128];                          // the gzipped bundle at the firmware's commit
    uint8_t *body;                          // the download: TZZONE_GZ_MAX + 1 bytes (one more
    size_t got;                             // tells a download past the cap)
    stage_t st;                             // the bundle, inflated into /sys/tmp
    files_hold_t hold;              // the files hold (files.h), given back at the end
} install_job_t;

static bool install_end(install_job_t *j) {
    http_close(j->req);
    heap_release(HEAP_FILES, j->body);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// The SHA-256 of tz/zones.bundle.gz at the firmware's commit: the only bytes a download is
// accepted as (cmake/bundle_hashes.cmake). Weak, so a host test can serve bundles of its own.
__attribute__((weak)) const uint8_t *tzzone_bundle_sha256(void) {
    static const uint8_t sha[WC_SHA256_DIGEST_SIZE] = SOS_TZ_BUNDLE_SHA256;
    return sha;
}

// The download is complete, and the connection closed (its TLS memory given back): check it is
// the commit's bundle, inflate it into the stage and put it in place (put_new_in_place()). All
// in this step: the inflate takes about 17 KB of writes today.
static bool install_done(shell_t *sh, install_job_t *j) {
    http_close(j->req);
    j->req = NULL;
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    wc_Sha256 sha;
    bool same = wc_InitSha256(&sha) == 0 &&
                wc_Sha256Update(&sha, j->body, (word32)j->got) == 0 &&
                wc_Sha256Final(&sha, digest) == 0 &&
                !memcmp(digest, tzzone_bundle_sha256(), sizeof(digest));
    wc_Sha256Free(&sha);
    if (!same) {
        shell_eprintf(sh, "time zone install: %s isn't this firmware's zone bundle (its SHA-256 "
                          "differs); the card's is unchanged\n", j->url);
        shell_job_failed(sh);
        return install_end(j);
    }
    FRESULT fr = stage_open(&j->st, TZZONE_BUNDLE);
    if (fr != FR_OK) {
        shell_eprintf(sh, "time zone install: staging " TZZONE_BUNDLE ": %s\n", files_error(fr));
        shell_job_failed(sh);
        return install_end(j);
    }
    if (inflate_into(sh, j->url, j->body, j->got, &j->st))
        put_new_in_place(sh, &j->st);       // commits it or removes it
    else
        stage_abort(&j->st);
    return install_end(j);
}

static bool install_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (cancel)
        return install_end(j);
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < TZZONE_STEP_US) {
        http_state_t s = http_poll(j->req);
        if (s == HTTP_FAILED) {
            shell_eprintf(sh, "time zone install: %s\n", http_error(j->req));
            shell_job_failed(sh);
            return install_end(j);
        }
        if (s < HTTP_BODY)
            return true;
        if (!j->shown) {
            j->shown = true;
            int status = http_response(j->req)->status;
            if (status != 200) {
                if (status == 404) {            // this commit isn't on GitHub: nothing else
                    shell_eprintf(sh, "time zone install: no zone bundle for this firmware (%s) "
                                      "on GitHub; build from a pushed commit, or:\n",
                                  sos_version);
                    shell_eprintf(sh, TZZONE_FROM_HINT);
                } else {
                    shell_eprintf(sh, "time zone install: %s: HTTP %d\n", j->url, status);
                }
                shell_job_failed(sh);
                return install_end(j);
            }
            shell_eprintf(sh, "downloading %s\n", j->url);
        }
        int n = http_read(j->req, j->body + j->got, TZZONE_GZ_MAX + 1 - j->got);
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE) {
                shell_eprintf(sh, "time zone install: %s\n", http_error(j->req));
                shell_job_failed(sh);
                return install_end(j);
            }
            return install_done(sh, j);
        }
        if (n == 0)
            return true;                    // nothing more yet
        j->got += (size_t)n;
        if (j->got > TZZONE_GZ_MAX) {
            shell_eprintf(sh, "time zone install: over %u KB: not a zone bundle\n",
                          TZZONE_GZ_MAX / 1024);
            shell_job_failed(sh);
            return install_end(j);
        }
    }
    return true;
}

static void install(shell_t *sh) {
    if (!sdcard_mount(sh))
        return;
    install_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    // The download's buffer, held while TLS is open: taken only if it leaves HEAP_RESERVE free
    // (and tls_admit() checks the handshake's own room after it). zlib's decoder comes once the
    // connection is closed (inflate_into()).
    if (j)
        j->body = heap_alloc_reserved(HEAP_FILES, TZZONE_GZ_MAX + 1);
    if (!j || !j->body) {
        shell_eprintf(sh, "time zone install: not enough memory for the download (%u KB, keeping "
                          "%u KB free)\n", (TZZONE_GZ_MAX + 1023) / 1024,
                      (unsigned)(heap_reserve() / 1024));
        shell_job_failed(sh);
        if (j)
            heap_release(HEAP_FILES, j);
        return;
    }
    if (!repo_url(sos_version, TZZONE_PATH, j->url, sizeof(j->url))) {
        shell_eprintf(sh, "time zone install: no zone bundle to download for this firmware (%s, "
                          "not a commit):\n", sos_version);
        shell_eprintf(sh, TZZONE_FROM_HINT);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j->body);
        heap_release(HEAP_FILES, j);
        return;
    }
    http_opts_t o = {.method = "GET", .url = j->url};
    const char *err = "";
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "time zone install: %s\n", err);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j->body);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->hold = files_hold();
    shell_run_job(sh, install_step, j);
}
#else
// No HTTP client or no gzip in this image (SOS_FEATURE_HTTP or SOS_FEATURE_ARCHIVE off): the
// bundle comes from a computer.
static void install(shell_t *sh) {
    shell_eprintf(sh, "time zone install: not in this build (no %s); put the bundle "
                      "on the card (tools/tz-install.sh) and run 'time zone install --from "
                      "<file>' on the console\n", SOS_HAVE_HTTP ? "gzip" : "HTTP client");
    shell_job_failed(sh);
}
#endif

// --- Tab ----------------------------------------------------------------------------------------

typedef struct {
    shell_value_fn fn;
    void *arg;
} tab_t;

static void tab_name(const char *name, void *arg) {
    tab_t *t = arg;
    t->fn(name, NULL, t->arg);
}

void tzzone_tab(shell_t *sh, shell_value_fn fn, void *arg) {
    fn("list", NULL, arg);
    if ((SOS_HAVE_HTTP && SOS_HAVE_ARCHIVE) || sh->io->admin)  // else only the console's --from
        fn("install", NULL, arg);
    if (!sh->io->admin)                     // setting a zone is console only
        return;
    fn("utc", NULL, arg);
    FIL f;
    if (!sdcard_mounted() || f_open(&f, TZZONE_BUNDLE, FA_READ) != FR_OK)
        return;
    tab_t t = {fn, arg};
    if (!too_big(&f))
        tzbundle_names(read_fil, &f, tab_name, &t);
    f_close(&f);
}

// --- the command --------------------------------------------------------------------------------

// Is s the word w, alone or followed by a space?
static const char *word(const char *s, const char *w) {
    size_t n = strlen(w);
    if (strncmp(s, w, n) || (s[n] && s[n] != ' '))
        return NULL;
    s += n;
    while (*s == ' ')
        s++;
    return s;
}

void tzzone_command(shell_t *sh, const char *args) {
    while (*args == ' ')
        args++;
    const char *list_prefix = word(args, "list");
    const char *after_install = word(args, "install");
    if (!*args)
        show(sh);
    else if (list_prefix)
        list(sh, list_prefix);
    else if (after_install && !*after_install)
        install(sh);
    else if (after_install && word(after_install, "--from"))
        install_from(sh, word(after_install, "--from"));
    else if (!strcasecmp(args, "utc"))
        clear(sh);
    else if (strlen(args) > TZBUNDLE_NAME_MAX) {
        shell_eprintf(sh, "not changed: no zone has a name that long\n");
        shell_job_failed(sh);
    } else
        set(sh, args);
}
