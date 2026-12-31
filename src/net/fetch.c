// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `fetch`: see fetch.h and docs/design/archives.md §3.
//
// A shell job, like cp: each step polls the request and moves what has arrived into a 4 KB
// buffer, written to the card (and hashed) when full, for up to STEP_US. With `-` for the file
// (docs/design/binary-pipes.md, phase 1) the body goes to the command's output instead, as much
// as the next command takes now (shell_write_space()), so a slow reader closes the TCP window;
// there is no .part then, and an existing file is never involved. Everything fetch says is a
// message (shell_eprintf()): it never mixes with the body. The request is pulled,
// not pushed (net/http.h), so a slow card slows the server down. The pure parts (where a
// redirect goes, the name a URL suggests, whether a name can be a file) are in http_msg.c and
// files/path.c, host tested.
//
// Over https, or plain http (archives.md §3.3). The transport is http.c's business: this file
// only warns that a plain hop isn't encrypted, and says when a plain body's size wasn't known
// (it ended at the TCP close, which a cut connection also gives): the hash is the check.
//
// The running SHA-256 is on the RP2350's SHA-256 block when it's free as the body starts
// (files/sha256hw.h), held until finish(), which every end goes through; else wolfCrypt's.

#include "net/fetch.h"

#include <stdio.h>
#include <string.h>

#include "pico/time.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/bigjob.h"
#include "files/sha256hw.h"
#if SOS_HAVE_FILES                  // with no card, only `fetch <url> -`
#include "files/files.h"
#include "files/partname.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#endif
#include "net/fetchline.h"
#include "net/http.h"
#include "shell/progline.h"
#include "lwip/opt.h"           // TCP_WND
#include "shell/termtext.h"

#define PATH_LEN      256           // as the file commands: a path of up to 255 bytes
#define BUF_SIZE      4096          // body bytes gathered before each write
#define STEP_US       20000         // work per job step, as the file commands
#define WAIT_SAY_US   2000000       // nothing yet after this long: say what it waits for
// Waiting for the network: at the latest after this, for the progress line and the timeouts
// (http.c): data, room and the end wake the loop, those don't.
#define NET_WAIT_US   500000
#define TYPE_MAX      64            // a longer Content-Type isn't shown in the status line
#define ERROR_BODY    256           // body bytes shown after a status that isn't 2xx
#if SOS_HAVE_FILES
// The URL's name: sized for FatFs's 255 UTF-16 units as UTF-8. Kept: a name over ext4's 255
// bytes but within this still gets path_remote_name_check()'s "too long".
#define NAME_MAX_UTF8 (255 * 3 + 1)
#endif
#define PLAIN_WARNING "http: not encrypted; check its hash\n"

typedef enum {
    F_HEADERS,                      // connecting, redirects, waiting for the headers
    F_BODY,                         // 2xx: saving the body
    F_ERROR_BODY,                   // another status: showing the start of the body
} fetch_phase_t;

typedef struct {
    http_req_t *req;
    fetch_phase_t phase;
    bool force;
    bool to_out;                    // `-`: the body is the command's output, not a file
    bool waited;                    // the "connecting"/"waiting" line has been said
#if SOS_HAVE_FILES
    bool open;                      // f is open
    bool created;                   // this job created the .part (and still owns it)
    bool kept;                      // install() kept the .part and said where it is
    fs_file_t f;                    // the .part, through the file layer as `who`
    fs_id_t part_id;                // and which file it is: only it is installed or deleted
    const fs_cred_t *who;           // files_cred() of the shell it started from, for the job
    char path[PATH_LEN];
    char part[PATH_LEN];
    files_hold_t hold;              // the files hold (files.h), given back at the end
#endif
    unsigned hops;                  // redirects reported
    wc_Sha256 sha;
    bool sha_ok;                    // sha initialised
    bool sha_hw;                    // hashing on the SHA-256 block instead (held until the end)
    uint64_t start_us, body_us, synced_at;
    progline_t line;                // the progress line (shell/progline.h)
    fetchline_rate_t rate;          // its recent rate
    uint64_t received;              // body bytes taken from the request
    uint64_t written;               // ... and written to the card
    size_t buf_len;
    union {
        _Alignas(4) uint8_t buf[BUF_SIZE];  // the block takes aligned data a word at a time
        struct {                    // before the job starts: the URL and the name it gives
            http_url_t url;
#if SOS_HAVE_FILES
            char name[NAME_MAX_UTF8];
#endif
        } setup;
    } u;
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
} fetch_job_t;

_Static_assert(sizeof(((fetch_job_t *)0)->u.buf) >= ERROR_BODY * 2 + 3, "error body text");

// Text from the server or a certificate, through the terminal filter (shell/termtext.h).
static void write_text(shell_t *sh, const char *s, size_t len) {
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    while (len) {
        size_t n = len < 128 ? len : 128;
        shell_ewrite(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    shell_ewrite(sh, out, termtext_flush(&t, out));
}

// The progress line (#677): on any terminal, not with `-` nor into a pipe or file, not while
// detached (progline.h decides). The recent rate is kept up whether or not a line is drawn.
static void draw_progress(shell_t *sh, fetch_job_t *j) {
    uint64_t now = time_us_64();
    uint64_t bps = fetchline_rate_bps(&j->rate, now, j->received);
    if (!progline_due(&j->line, sh))
        return;
    const http_resp_t *p = http_response(j->req);
    char text[96];
    fetchline_text(text, sizeof(text), j->received, p->has_length, p->length, now - j->body_us,
                   bps);
    progline_draw(&j->line, sh, text, NULL);
}

// Nothing has come WAIT_SAY_US after the start (#677): say once what fetch waits for, so a slow
// handshake doesn't look like a hang. Only to someone at a terminal; a script waits anyway.
static void say_waiting(shell_t *sh, fetch_job_t *j, http_state_t s) {
    if (j->waited || time_us_64() - j->start_us < WAIT_SAY_US || !shell_has_terminal(sh))
        return;
    j->waited = true;
    http_url_t u;
    if (s == HTTP_CONNECTING && !http_url_parse_any(http_url(j->req), &u, true))
        shell_eprintf(sh, "connecting to %s ...\n", u.host);
    else
        shell_eprintf(sh, "waiting for the response ...\n");
}

// The response is in and its body follows (#677): its status, its size and its type, on any
// shell, before the body, e.g. "200 OK: 51892456 bytes (49.5 MB), application/x-gzip". The
// reason and the type are the server's text: filtered.
static void say_status(shell_t *sh, fetch_job_t *j) {
    const http_resp_t *p = http_response(j->req);
    char size[64], type[TYPE_MAX + 1];
    shell_eprintf(sh, "%d ", p->status);
    write_text(sh, p->reason, strlen(p->reason));
    shell_eprintf(sh, ": %s", fetchline_size_text(size, sizeof(size), p->has_length, p->length));
    if (http_resp_header(p, "content-type", type, sizeof(type))) {
        shell_ewrite(sh, ", ", 2);
        write_text(sh, type, strlen(type));
    }
    shell_ewrite(sh, "\n", 1);
}

// Each redirect followed: `-> <url>` (printable ASCII: http_url_parse() takes nothing else).
static void report_hops(shell_t *sh, fetch_job_t *j) {
    unsigned n = http_redirects(j->req);
    if (n == j->hops)
        return;
    j->hops = n;
    const char *url = http_url(j->req);
    shell_ewrite(sh, "-> ", 3);
    shell_ewrite(sh, url, strlen(url));
    shell_ewrite(sh, "\n", 1);
    if (http_plain(j->req))
        shell_eprintf(sh, PLAIN_WARNING);
}

// After a failed request: if the handshake failed for want of a trusted root, say which and
// what to do about it. Not when the approved list wasn't used: the error has said so and why, and
// the root may be in it.
static void tls_hint(shell_t *sh, const fetch_job_t *j) {
    const tls_stats_t *ts = http_tls_stats(j->req);
    if (!ts || !ts->untrusted || ts->roots_unused)
        return;
    if (ts->untrusted_issuer[0]) {
        shell_eprintf(sh, "fetch: no trusted root for ");
        write_text(sh, ts->untrusted_issuer, strlen(ts->untrusted_issuer));
        shell_ewrite(sh, "\n", 1);
    }
    http_url_t u;                               // the host whose chain failed (the last hop)
    if (!http_url_parse_any(http_url(j->req), &u, true))
        shell_eprintf(sh, "fetch: to trust its root, run 'tls roots add %s' as root "
                         "(man tls)\n", u.host);
    else
        shell_eprintf(sh, "fetch: to trust its root, run 'tls roots add <host>' as root "
                         "(man tls)\n");
}

static void hash(fetch_job_t *j, const uint8_t *p, size_t n) {
    if (j->sha_hw)
        sha256hw_update(p, n);
    else
        wc_Sha256Update(&j->sha, p, (word32)n);
}

// `-`: the bytes just read (at the start of the buffer) are the command's output.
static void put_out(shell_t *sh, fetch_job_t *j, size_t n) {
    hash(j, j->u.buf, n);
    shell_write(sh, (const char *)j->u.buf, n);
    j->written += n;
}

#if SOS_HAVE_FILES
// Write the gathered body to the .part, hashing it. FS_OK, or why not: a short write is
// FS_NOSPC, the card full.
static fs_err_t flush(fetch_job_t *j) {
    if (!j->buf_len)
        return FS_OK;
    size_t put;
    fs_err_t err = fs_write(&j->f, j->u.buf, j->buf_len, &put);
    if (err != FS_OK)
        return err;
    hash(j, j->u.buf, j->buf_len);
    j->written += j->buf_len;
    j->buf_len = 0;
    return files_sync_if_due(&j->f, &j->synced_at);
}

// The .part is complete and closed: put it in place of <file> (files_install_part(), which
// replaces an old <file> with -f). NULL, or why not. When the .part must be kept, j->created is
// cleared and j->kept set, so finish() neither deletes it nor says "nothing saved"; the helper
// has said where the download is.
static const char *install(shell_t *sh, fetch_job_t *j) {
    const char *why;
    files_install_t r = files_install_part(sh, "fetch", "download", j->part, &j->part_id, j->path,
                                           j->force, FS_MODE_FILE, &why);   // permissions.md §5
    if (r == FILES_KEPT) {
        j->created = false;
        j->kept = true;
    }
    return r == FILES_INSTALLED ? NULL : why;
}
#endif

static void print_summary(shell_t *sh, fetch_job_t *j) {
    uint64_t us = time_us_64() - j->body_us;
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    char hex[2 * WC_SHA256_DIGEST_SIZE + 1];
    if (j->sha_hw) {
        sha256hw_finish(digest);
        j->sha_hw = false;
    } else {
        wc_Sha256Final(&j->sha, digest);
    }
    for (size_t i = 0; i < sizeof(digest); i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    if (j->to_out)
        shell_eprintf(sh, "fetched %llu bytes in %llu.%01llu s (%u KB/s)\n",
                      (unsigned long long)j->written, (unsigned long long)(us / 1000000),
                      (unsigned long long)(us / 100000 % 10), progline_rate_kbs(j->written, us));
#if SOS_HAVE_FILES
    else
        shell_eprintf(sh, "saved %s: %llu bytes in %llu.%01llu s (%u KB/s)\n", j->path,
                      (unsigned long long)j->written, (unsigned long long)(us / 1000000),
                      (unsigned long long)(us / 100000 % 10), progline_rate_kbs(j->written, us));
#endif
    shell_eprintf(sh, "sha256: %s\n", hex);
    // Plain http without a length ended at the TCP close: a cut connection looks the same.
    if (http_plain(j->req) && http_response(j->req)->ended_by_close)
        shell_eprintf(sh, "size not known: check its hash\n");
}

typedef enum {
    END_DONE,                       // the request is complete: install the .part
    END_FAILED,                     // why says what went wrong
    END_STOPPED,                    // Ctrl-C, or the session ended
    END_SAID,                       // the job has said all there is to say
} fetch_end_t;

// The job ends. Frees everything. Returns false (for the step).
static bool finish(shell_t *sh, fetch_job_t *j, fetch_end_t how, const char *why) {
    progline_clear(&j->line, sh);
    if (how == END_DONE && j->to_out) {
        print_summary(sh, j);
#if SOS_HAVE_FILES
    } else if (how == END_DONE) {
        fs_err_t err = flush(j);
        fs_err_t cr = fs_close(&j->f);
        j->open = false;
        if (err == FS_OK)
            err = cr;
        why = err == FS_OK ? install(sh, j) : fs_strerror(err);
        if (why) {
            how = END_FAILED;
            shell_eprintf(sh, "fetch: %s: %s\n", j->path, why);
        } else {
            print_summary(sh, j);
        }
#endif
    } else if (how == END_FAILED) {
        shell_eprintf(sh, "fetch: %s\n", why);
        if (j->phase == F_HEADERS)
            tls_hint(sh, j);
    }
#if SOS_HAVE_FILES
    if (j->open) {
        fs_close(&j->f);                        // on a changed card: FS_STALE, nothing to do
        j->open = false;
    }
    if (how != END_DONE && j->created && !files_card_changed(j->hold))
        // A cut download never looks finished (unless the name is on another card now, #446).
        files_remove_made(sh, "fetch", j->who, j->part, &j->part_id);
    bool kept = j->kept;
#else
    bool kept = false;
#endif
    if (how != END_DONE && j->phase == F_BODY && !kept) {
        shell_eprintf(sh, "fetch: %s after %llu bytes%s\n",
                      how == END_STOPPED ? "stopped" : "failed", (unsigned long long)j->received,
                      j->to_out ? "" : "; nothing saved");
    } else if (how == END_STOPPED) {
        shell_eprintf(sh, "fetch: stopped%s\n", j->to_out ? "" : "; nothing saved");
    }
    if (how == END_FAILED || how == END_SAID)
        shell_job_failed(sh);                   // a pipe after it gets SHELL_IN_FAILED
    if (j->sha_hw)
        sha256hw_abort();                       // not finished: an error, Ctrl-C, the session
    if (j->sha_ok)
        wc_Sha256Free(&j->sha);
    http_close(j->req);
#if SOS_HAVE_FILES
    files_release(j->hold);
#endif
    const void *big = j->big;
    heap_release(HEAP_FILES, j);
    bigjob_end(big);
    return false;
}

// The headers of the last hop are in. A complete response (200, 203) opens the .part; anything
// else, a 206 or 204 too, shows its status (#514: a fragment was saved and hashed as the file).
// False if the job can't go on (after saying why).
static bool headers_in(shell_t *sh, fetch_job_t *j) {
    const http_resp_t *p = http_response(j->req);
    if (!http_status_complete(p->status)) {
        shell_eprintf(sh, "fetch: HTTP/1.%d %d ", p->minor, p->status);
        write_text(sh, p->reason, strlen(p->reason));
        shell_ewrite(sh, "\n", 1);
        j->phase = F_ERROR_BODY;
        return true;
    }
#if SOS_HAVE_FILES
    if (!j->to_out) {
        // A new file only: a .part already there is someone's file, not ours to truncate or
        // remove (#556).
        fs_err_t err = files_open_new(&j->f, j->who, j->part, &j->part_id);  // private until installed
        if (err != FS_OK) {
            if (err == FS_EXIST)
                files_part_exists(sh, "fetch", j->part);
            else
                shell_eprintf(sh, "fetch: %s: %s\n", j->part, fs_strerror(err));
            return false;
        }
        j->open = j->created = true;
    }
#endif
    j->sha_hw = sha256hw_begin();
    if (!j->sha_hw) {
        if (wc_InitSha256(&j->sha) != 0) {
            shell_eprintf(sh, "fetch: the hash couldn't start\n");
            return false;
        }
        j->sha_ok = true;
    }
    say_status(sh, j);
    j->phase = F_BODY;
    j->body_us = j->synced_at = time_us_64();
    fetchline_rate_start(&j->rate, j->body_us);
    progline_start(&j->line, sh, !j->to_out);   // the first line PROGLINE_EVERY_US from now
    return true;
}

// A status that isn't 2xx: show up to ERROR_BODY bytes of what came with it, filtered, and
// end. True while more may come.
static bool error_body(shell_t *sh, fetch_job_t *j) {
    int n = 0;
    if (j->buf_len < ERROR_BODY) {
        n = http_read(j->req, j->u.buf + j->buf_len, ERROR_BODY - j->buf_len);
        if (n > 0)
            j->buf_len += (size_t)n;
        if (n == 0)
            return true;
    }
    termtext_t t = TERMTEXT_INIT;
    char *text = (char *)j->u.buf + ERROR_BODY;
    size_t len = termtext_filter(&t, j->u.buf, j->buf_len, text);
    len += termtext_flush(&t, text + len);
    shell_ewrite(sh, text, len);
    if (len && text[len - 1] != '\n')
        shell_ewrite(sh, "\n", 1);
    if (!j->to_out)
        shell_eprintf(sh, "fetch: nothing saved\n");
    return false;
}

static bool fetch_step(shell_t *sh, void *arg, bool cancel) {
    fetch_job_t *j = arg;
    if (cancel)
        return finish(sh, j, END_STOPPED, NULL);
#if SOS_HAVE_FILES
    // A card pulled and put back since the start: the .part and <file> are names on another card
    // (#446). `fetch -` never touches the card.
    if (!j->to_out && files_card_changed(j->hold))
        return finish(sh, j, END_FAILED, FILES_CARD_CHANGED);
#endif
    uint64_t t0 = time_us_64();
    enum { NEXT_NOW, NEXT_ROOM, NEXT_NET } next = NEXT_NOW;   // what ended the step's rounds
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (j->phase == F_HEADERS) {
            http_state_t s = http_poll(j->req);
            report_hops(sh, j);
            if (s == HTTP_FAILED)
                return finish(sh, j, END_FAILED, http_error(j->req));
            if (s < HTTP_BODY) {
                say_waiting(sh, j, s);
                shell_job_wait_event(sh, WAKE_NET, time_us_64() + NET_WAIT_US);
                return true;
            }
            if (!headers_in(sh, j))
                return finish(sh, j, END_SAID, NULL);
        }
        if (j->phase == F_ERROR_BODY)
            return error_body(sh, j) || finish(sh, j, END_SAID, NULL);
        size_t want = sizeof(j->u.buf) - j->buf_len;
        if (j->to_out) {                        // only what the next command takes now
            int space = shell_write_space(sh);
            if (!shell_output_piped(sh))
                space /= 2;                     // the terminal: room for "\n" -> "\r\n"
            if (space <= 0) {
                next = NEXT_ROOM;
                break;
            }
            if ((size_t)space < want)
                want = (size_t)space;
        }
        int n = http_read(j->req, j->u.buf + j->buf_len, want);
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE)
                return finish(sh, j, END_FAILED, http_error(j->req));
            return finish(sh, j, END_DONE, NULL);
        }
        if (n == 0) {
            next = NEXT_NET;
            break;
        }
        j->received += (size_t)n;
        if (j->to_out) {
            put_out(sh, j, (size_t)n);
            continue;
        }
#if SOS_HAVE_FILES
        j->buf_len += (size_t)n;
        if (j->buf_len == sizeof(j->u.buf)) {
            fs_err_t err = flush(j);
            if (err != FS_OK)
                return finish(sh, j, END_FAILED, fs_strerror(err));
        }
#endif
    }
    draw_progress(sh, j);
    // Data, room and the server's end wake the loop; the timeouts and the progress line don't.
    if (next == NEXT_ROOM)
        shell_job_wait_room(sh, time_us_64() + SHELL_WAIT_MAX_US);
    else if (next == NEXT_NET)
        shell_job_wait_event(sh, WAKE_NET, time_us_64() + NET_WAIT_US);
    else
        shell_job_ready(sh);                    // the budget ran out, or someone typed
    return true;
}

static void usage(shell_t *sh) {
    shell_job_misused(sh);
    shell_job_failed(sh);                       // nothing comes: a pipe after it isn't fed
#if SOS_HAVE_FILES
    shell_eprintf(sh, "usage: fetch [-f] [-k] <url> [<file>]\n"
                      "       fetch [-k] <url> - | <command>\n");
#else
    shell_eprintf(sh, "usage: fetch [-k] <url> - | <command>  (no card on this board: no files)\n");
#endif
}

#if SOS_HAVE_FILES
// What is at `path`, as `who` sees it: FS_OK and its kind, or why not. Not inlined: the
// fs_stat_t (296 bytes) is in this frame only, not in fetch_command()'s under the job's start.
static __attribute__((noinline)) fs_err_t kind_at(const fs_cred_t *who, const char *path,
                                                  uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    return err;
}

// Where the body goes: <file>, the URL's name inside <file> if it's a directory, or the URL's
// name in the working directory. Fills j->path and j->part; false after saying why.
static bool destination(shell_t *sh, fetch_job_t *j, const char *file) {
    const char *name = j->u.setup.name;
    const char *bad = http_url_name(j->u.setup.url.path, j->u.setup.name, NAME_MAX_UTF8);
    if (!bad)
        bad = path_remote_name_check(name);
    if (!path_resolve(sh->cwd, file ? file : "", j->path, PATH_LEN)) {
        shell_eprintf(sh, "fetch: path too long\n");
        return false;
    }
    if (!sdcard_mount(sh))
        return false;
    // The shell's cred, kept for the job's steps: the same whatever becomes of the session.
    j->who = files_cred(sh);
    fs_err_t walk = asdir_dots(j->who, sh->cwd, file ? file : "");
    if (walk != FS_OK) {
        shell_eprintf(sh, "fetch: %s: %s\n", file, fs_strerror(walk));
        return false;
    }
    uint8_t kind;
    bool dir = !strcmp(j->path, "/") || (kind_at(j->who, j->path, &kind) == FS_OK &&
                                         kind == FS_KIND_DIR);
    if (!dir && file && path_names_dir(file)) {      // as wget -O x/: nothing is written
        shell_eprintf(sh, "fetch: %s: %s\n", file, fs_strerror(FS_ISDIR));
        return false;
    }
    if (dir) {
        if (bad) {
            shell_eprintf(sh, "fetch: no file name from the URL (%s): give one after the URL\n",
                         bad);
            return false;
        }
        // The directory's path, copied into j->part (part_name() fills it below): no second
        // PATH_LEN buffer in this frame, which inlines into fetch_command()'s above kind_at().
        strcpy(j->part, j->path);
        if (!path_join(j->part, name, j->path, PATH_LEN)) {
            shell_eprintf(sh, "fetch: path too long\n");
            return false;
        }
    }
    if (!part_name(j->part, PATH_LEN, j->path)) {
        shell_eprintf(sh, "fetch: path too long\n");
        return false;
    }
    files_note_change(sh, j->path);
    files_note_change(sh, j->part);
    if (kind_at(j->who, j->path, &kind) == FS_OK) {
        if (kind == FS_KIND_DIR) {
            shell_eprintf(sh, "fetch: %s: is a directory\n", j->path);
            return false;
        }
        if (!j->force) {
            shell_eprintf(sh, "fetch: %s: exists (-f replaces it)\n", j->path);
            return false;
        }
    }
    return true;
}
#endif

void fetch_command(shell_t *sh, int argc, char **argv) {
    bool force = false, downgrade = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'f') {
                force = true;
            } else if (*o == 'k') {
                downgrade = true;
            } else {
                usage(sh);
                return;
            }
        }
    if (argc - i < 1 || argc - i > 2 || !*argv[i] || (argv[i + 1] && !*argv[i + 1])) {
        usage(sh);
        return;
    }
    const char *url = argv[i], *file = argv[i + 1];
    bool to_out = file && !strcmp(file, "-");
#if !SOS_HAVE_FILES
    if (!to_out || force) {             // no file to write or replace
        usage(sh);
        return;
    }
#endif

    const char *other = bigjob_try_begin("fetch", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "", other);
        shell_job_failed(sh);
        return;
    }
    // The URL as typed may carry a token, and the job is never wiped: SRAM (psram.md §3.3)
    fetch_job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "fetch: out of memory\n");
        bigjob_end(shell_job_owner(sh));
        shell_job_failed(sh);
        return;
    }
    j->big = shell_job_owner(sh);
    j->force = force;
    j->to_out = to_out;
    const char *err = http_url_parse_any(url, &j->u.setup.url, true);
    if (err) {
        shell_eprintf(sh, "fetch: %s\n", err);
        goto fail;
    }
#if SOS_HAVE_FILES
    if (!to_out && !destination(sh, j, file))
        goto fail;
#endif
    http_opts_t o = {
        .method = "GET",
        .url = url,
        .max_redirects = HTTP_REDIRECTS_MAX,
        .allow_plain = true,
        .allow_downgrade = downgrade,
        // The largest window (#678): one connection's rate is window / round-trip time, and a
        // download is what it's for. Its receive buffer is TCP_WND too, freed when it closes;
        // every other connection keeps 8 segments.
        .rx_window = TCP_WND,
        .root = shell_is_root(sh),
    };
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "fetch: %s\n", err);
        goto fail;
    }
    if (http_plain(j->req))
        shell_eprintf(sh, PLAIN_WARNING);
    j->start_us = time_us_64();
    j->buf_len = 0;                             // the setup data is done with
#if SOS_HAVE_FILES
    j->hold = files_hold();
#endif
    shell_run_job(sh, fetch_step, j);
    return;
fail:
    heap_release(HEAP_FILES, j);
    bigjob_end(shell_job_owner(sh));
    shell_job_failed(sh);
}
