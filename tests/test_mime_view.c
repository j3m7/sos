// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mime_view.c: the render job through the file layer over its card in memory
// (src/fs/fs_mem.c; over ext4 as its twin), with the fixtures of tests/data/mime/ and messages
// made here: what the view file says, the part chosen (D3), the part list, TEXT_ONLY and
// HEADER_ONLY, the lock handed over and released on every path, `done` last, Ctrl-C, a failed
// open, a view file held open elsewhere (FS_BUSY), the shell's cred for the view file.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "edit/edit.h"
#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/mail_cmd.h"
#include "mail/mime_view.h"
#include "test.h"

// --- what mime_view.c needs from the rest of SOS --------------------------------------------------

static bool locked;
bool mail_lock_take(void) {
    if (locked)
        return false;
    locked = true;
    return true;
}
void mail_lock_release(void) {
    CHECK(locked);                      // released once, by whoever holds it
    locked = false;
}

static char said[4096];
static int failed_calls;
static void say(const char *fmt, va_list ap) {
    size_t n = strlen(said);
    vsnprintf(said + n, sizeof(said) - n, fmt, ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
}

// files.c's rule: the console's cred for the console, else a user's.
const fs_cred_t *files_cred_of(uint16_t uid) { return uid ? &FS_USER : &FS_ROOT; }
const fs_cred_t *files_cred(const shell_t *sh) {
    return shell_is_root(sh) ? &FS_ROOT : &FS_USER;
}

// The command's output, for MIME_VIEW_OUTPUT: what shell_write() got, and how much it takes a
// call (shell_write_space(), which the job halves for line ends).
static char *written;
static size_t written_n, written_cap;
static int space = 4096;
static bool piped_out;
bool shell_output_piped(const shell_t *sh) {
    (void)sh;
    return piped_out;
}
// shell_capture_call()'s run (shell.h): the output is piped to the capture all the same.
static bool captured_for_view;
bool shell_captured_for_view(const shell_t *sh) {
    (void)sh;
    return captured_for_view;
}
int shell_write_space(shell_t *sh) {
    (void)sh;
    return space;
}
void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    CHECK(len <= (size_t)space / 2);
    while (written_n + len + 1 > written_cap)
        written = realloc(written, written_cap = written_cap ? 2 * written_cap : 4096);
    memcpy(written + written_n, buf, len);
    written_n += len;
    written[written_n] = '\0';
}

// The job runs here as shell_poll() would run it: step until false; `cancel_at` cancels at that
// step. A `done` that starts another job (the pager) leaves sh->job.fn set to it: then the step
// returns true and the shell keeps it, which is checked.
static int steps, cancel_at;
// The files holds (tests/stub_sdcard_gen.c, #849): the message and the view file count while
// open; when the job ends (done, failed or cancelled) all are given back, once.
extern int stub_holders, stub_bad_releases;
static int most_holders;
static void no_holds_left(void) {
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
}
static bool as_chain;           // run the job as a line's command: sh->job.fn is chain_step
static bool other_job(shell_t *sh, void *arg, bool cancel) {
    (void)sh, (void)arg, (void)cancel;
    return false;
}
// A line with stages (shell_core.c's chain): sh->job.fn is the chain's step, which steps the
// command's; the command's job never is sh->job.fn.
static shell_job_fn chain_cmd;
static void *chain_cmd_arg;
static bool chain_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    CHECK(chain_cmd != NULL);
    if (!chain_cmd)
        return false;
    bool more = chain_cmd(sh, chain_cmd_arg, cancel);
    if (!more)
        chain_cmd = NULL;       // the command ended: its arg is never used again
    return more;
}
static int chain_tag;

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    if (as_chain) {
        chain_cmd = step;
        chain_cmd_arg = arg;
        step = chain_step;
        arg = &chain_tag;
    }
    sh->job.fn = step;
    sh->job.arg = arg;
    steps = 0;
    while (sh->job.fn == step && sh->job.arg == arg) {
        steps++;
        bool cancel = cancel_at && steps == cancel_at;
        bool more = step(sh, arg, cancel);
        if (stub_holders > most_holders)
            most_holders = stub_holders;
        if (cancel) {
            CHECK(!more);
            sh->job.fn = NULL;
            no_holds_left();
            return;
        }
        if (!more) {
            if (!as_chain)              // (a chain's test breaks the rule on purpose)
                CHECK(sh->job.fn == step); // a step that ends never leaves a new job behind
            sh->job.fn = NULL;
            no_holds_left();
            return;
        }
    }
    no_holds_left();                    // `done` started another job: the view's are back
}

static int pager_opened;
void edit_view_file(shell_t *sh, const char *path, const char *name) {
    (void)sh, (void)path, (void)name;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);  // the render's block is back before the pager's window
    pager_opened++;
}

// --- a card and a render --------------------------------------------------------------------------

static bool card_made;
static shell_t sh;

static void card(void) {
    if (!card_made) {
        card_made = true;
        fs_mem_reset();
        fs_mem_set_capacity(16u << 20);
        fs_init(&fs_mem_backend);    // mime_view.c's calls go through the layer to it
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp"), FS_OK);
    }
}

static void put_file(const char *path, const void *data, size_t n) {
    CHECK_EQ(fs_mem_put(path, data, n), FS_OK);
}

static char *slurp(const char *path, size_t *len) {
    size_t n = 0;
    char probe;
    if (fs_mem_get(path, &probe, 0, &n) != FS_OK)       // the size alone
        return NULL;
    char *b = malloc(n + 1);
    size_t got = 0;
    CHECK(fs_mem_get(path, b, n, &got) == FS_OK && got == n);
    b[n] = '\0';
    if (len)
        *len = n;
    return b;
}

static char *host_file(const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", MIME_FIXTURES_DIR, name);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    CHECK(fread(b, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    b[n] = '\0';
    *len = (size_t)n;
    return b;
}

typedef struct {
    int calls;
    mime_view_status_t st;
    bool locked_then;
    char path[64];
    bool start_job;                     // start another job in done, as the pager does
} done_t;

static void on_done(shell_t *s, mime_view_status_t st, const char *out_path, void *arg) {
    done_t *d = arg;
    d->calls++;
    d->st = st;
    d->locked_then = locked;
    snprintf(d->path, sizeof(d->path), "%s", out_path);
    if (d->start_job && st == MIME_VIEW_DONE) {
        s->job.fn = other_job;
        s->job.arg = NULL;
    }
}

#define MSG "/var/mail-msg.eml"
#define OUT "/var/tmp/65534/mail-view-0.txt"   // FS_USER's staging directory, made by the firmware

static done_t done;
static char *view;              // the view file after the render (freed by the next render)

// Render `data` as the stored message; the view file's text in `view`.
static mime_view_status_t render(const void *data, size_t n, unsigned flags) {
    card();
    put_file(MSG, data, n);
    memset(&done, 0, sizeof(done));
    said[0] = '\0';
    failed_calls = 0;
    CHECK(mail_lock_take());
    most_holders = 0;
    mime_view_render(&sh, "mail read", MSG, OUT, flags, on_done, &done);
    no_holds_left();                    // also when it failed before any step
    CHECK(!locked);                     // released, whatever happened
    CHECK_EQ(done.calls, 1);
    CHECK(!done.locked_then);           // before done
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    free(view);
    view = slurp(OUT, NULL);
    if (getenv("MIME_VIEW_DUMP"))
        fprintf(stderr, "----- status %d, %d steps\n%s", (int)done.st, steps, view ? view : "");
    return done.st;
}

static mime_view_status_t render_fixture(const char *name, unsigned flags) {
    size_t n;
    char *m = host_file(name, &n);
    mime_view_status_t st = render(m, n, flags);
    free(m);
    return st;
}

#define HAS(s) do {                                                                          \
        bool has_ = view && strstr(view, (s));                                               \
        CHECK(has_);                                                                         \
        if (!has_)                                                                           \
            fprintf(stderr, "  view:\n%s\n  wanted: \"%s\"\n", view ? view : "(none)", (s)); \
    } while (0)
#define LACKS(s) do {                                                                        \
        bool has_ = view && strstr(view, (s));                                               \
        CHECK(!has_);                                                                        \
        if (has_)                                                                            \
            fprintf(stderr, "  view:\n%s\n  not wanted: \"%s\"\n", view, (s));               \
    } while (0)

// Nothing in the view file that would act on a terminal.
static void check_clean(void) {
    for (const unsigned char *p = (const unsigned char *)view; p && *p; p++)
        CHECK(*p >= 0x20 || *p == '\n' || *p == '\t');
}

// --- tests ------------------------------------------------------------------------------------------

TEST(plain) {
    CHECK_EQ(render_fixture("plain.eml", 0), MIME_VIEW_DONE);
    HAS("From: Ann Example <ann@example.com>\n");
    HAS("Subject: plain\n");
    LACKS("Content-Type");
    LACKS("\r");
    LACKS("-----");                     // one part: no list
    check_clean();
    CHECK(steps >= 2);
}

TEST(alternative_shows_the_plain_text) {
    CHECK_EQ(render_fixture("alternative.eml", 0), MIME_VIEW_DONE);
    LACKS("HTML");                      // not the HTML alternative ("<p>HTML <b>body</b>.</p>")
    HAS("\nPlain body.\n");
    LACKS("(HTML, shown as text)");
    HAS("\n2     -");                   // the HTML alternative listed as part 2
    HAS("text/html");
    check_clean();
}

TEST(html_only) {
    CHECK_EQ(render_fixture("html-only.eml", 0), MIME_VIEW_DONE);
    HAS("(HTML, shown as text)\n");
    LACKS("<p>");
    check_clean();
}

TEST(mixed_lists_the_attachments) {
    CHECK_EQ(render_fixture("mixed.eml", 0), MIME_VIEW_DONE);
    HAS("\n2     report.pdf");
    HAS("application/pdf");
    HAS("\n3     photo.png");
    HAS("image/png");
    HAS("'mail save <account> <n> <part>'");
    check_clean();
}

TEST(nested_picks_through_alternative) {
    CHECK_EQ(render_fixture("nested.eml", 0), MIME_VIEW_DONE);
    LACKS("(HTML, shown as text)");
    HAS("text/html");                   // the other alternative, listed
    HAS("image/png");
    check_clean();
}

TEST(rfc2231_and_encoded_subject) {
    CHECK_EQ(render_fixture("rfc2231.eml", 0), MIME_VIEW_DONE);
    HAS("Subject: caf\xc3\xa9 \xe2\x82\xac\n");
    HAS("\xe2\x82\xac uro.pdf");
    check_clean();
}

TEST(rfc822_listed_not_opened) {
    CHECK_EQ(render_fixture("rfc822.eml", 0), MIME_VIEW_DONE);
    HAS("forwarded.eml");
    HAS("message/rfc822");
    LACKS("\n2.1");                     // its parts aren't lines of the list
    CHECK_EQ(render_fixture("rfc822-single.eml", 0), MIME_VIEW_DONE);
    HAS("message/rfc822");
    LACKS("\n2.1");
}

TEST(other_fixtures) {
    static const char *const names[] = {"base64.eml", "qp.eml", "deep.eml", "not-mime.eml",
                                        "missing-boundary.eml"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CHECK_EQ(render_fixture(names[i], 0), MIME_VIEW_DONE);
        check_clean();
        CHECK(view && strstr(view, "Subject: "));
    }
}

TEST(decodes_qp_base64_charsets) {
    static const char qp[] =
        "Subject: q\r\nContent-Type: text/plain; charset=iso-8859-1\r\n"
        "Content-Transfer-Encoding: quoted-printable\r\n\r\ncaf=E9 =\r\nsoft\r\n";
    CHECK_EQ(render(qp, sizeof(qp) - 1, MIME_VIEW_TEXT_ONLY), MIME_VIEW_DONE);
    CHECK(view && !strcmp(view, "caf\xc3\xa9 soft\n"));
    static const char b64[] =
        "Subject: b\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\naMOpbGxvCg==\r\n";
    CHECK_EQ(render(b64, sizeof(b64) - 1, MIME_VIEW_TEXT_ONLY), MIME_VIEW_DONE);
    CHECK(view && !strcmp(view, "h\xc3\xa9llo\n"));
}

TEST(hostile_bytes_are_made_safe) {
    static const char m[] =
        "Subject: =?utf-8?q?x=1B[2Jy?=\r\nFrom: a\x1b]0;t\x07 <a@b>\r\n\r\n"
        "line\x1b[31m red\r\nbell\x07\r\nlone\rcr\x9b\r\n";
    CHECK_EQ(render(m, sizeof(m) - 1, 0), MIME_VIEW_DONE);
    check_clean();
    LACKS("\x1b");
    HAS("line.[31m red\n");
    HAS("lone\ncr");
}

TEST(text_only) {
    CHECK_EQ(render_fixture("mixed.eml", MIME_VIEW_TEXT_ONLY), MIME_VIEW_DONE);
    LACKS("Subject:");
    LACKS("report.pdf");
    LACKS("-----");
    CHECK(view && view[0] && view[strlen(view) - 1] == '\n');
    static const char img[] =
        "Subject: i\r\nContent-Type: image/png\r\nContent-Transfer-Encoding: base64\r\n\r\n"
        "iVBORw0KGgo=\r\n";
    CHECK_EQ(render(img, sizeof(img) - 1, MIME_VIEW_TEXT_ONLY), MIME_VIEW_NO_TEXT);
    CHECK(view && !view[0]);
    CHECK_EQ(render(img, sizeof(img) - 1, 0), MIME_VIEW_DONE);
    HAS("(no text part to show)");
    HAS("\n1     -");                   // the image, listed
    HAS("image/png");
}

TEST(header_only) {
    static const char h[] = "Subject: big\r\nFrom: a@b\r\nContent-Type: text/plain\r\n";
    CHECK_EQ(render(h, sizeof(h) - 1, MIME_VIEW_HEADER_ONLY), MIME_VIEW_DONE);
    HAS("Subject: big\n");
    HAS("(stored as its header only: over 1 MB)\n");
    CHECK_EQ(render(h, sizeof(h) - 1, MIME_VIEW_HEADER_ONLY | MIME_VIEW_TEXT_ONLY),
             MIME_VIEW_NO_TEXT);
    CHECK(view && !view[0]);
}

TEST(folded_and_long_header_fields) {
    char m[4096];
    int n = snprintf(m, sizeof(m), "Subject: one\r\n two\r\n\tthree\r\nTo: ");
    for (int i = 0; i < 1500; i++)
        m[n++] = 'x';
    n += snprintf(m + n, sizeof(m) - (size_t)n, "\r\nCc: c@d\r\n\r\nbody\r\n");
    CHECK_EQ(render(m, (size_t)n, 0), MIME_VIEW_DONE);
    HAS("Subject: one two three\n");    // RFC 2047's decoder makes the tab a blank
    HAS("xxx ...\n");                   // cut at 1 KB
    HAS("Cc: c@d\n");
    HAS("\nbody\n");
}

TEST(large_message_in_steps) {
    // 300 KB of text, base64: decoded exactly, in many steps.
    size_t raw_n = 300 * 1024;
    char *raw = malloc(raw_n);
    for (size_t i = 0; i < raw_n; i++)
        raw[i] = (i % 61 == 60) ? '\n' : (char)('a' + i % 26);
    static const char hdr[] = "Subject: big\r\nContent-Type: text/plain; charset=us-ascii\r\n"
                              "Content-Transfer-Encoding: base64\r\n\r\n";
    static const char al[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t cap = sizeof(hdr) + raw_n * 2;
    char *m = malloc(cap);
    size_t k = sizeof(hdr) - 1, col = 0;
    memcpy(m, hdr, k);
    for (size_t i = 0; i < raw_n; i += 3) {
        uint32_t v = (uint32_t)(uint8_t)raw[i] << 16 |
                     (uint32_t)(uint8_t)(i + 1 < raw_n ? raw[i + 1] : 0) << 8 |
                     (uint8_t)(i + 2 < raw_n ? raw[i + 2] : 0);
        m[k++] = al[v >> 18 & 63];
        m[k++] = al[v >> 12 & 63];
        m[k++] = i + 1 < raw_n ? al[v >> 6 & 63] : '=';
        m[k++] = i + 2 < raw_n ? al[v & 63] : '=';
        if ((col += 4) == 76) {
            m[k++] = '\r';
            m[k++] = '\n';
            col = 0;
        }
    }
    CHECK_EQ(render(m, k, MIME_VIEW_TEXT_ONLY), MIME_VIEW_DONE);
    size_t want = raw_n + (raw[raw_n - 1] != '\n');
    CHECK(view && strlen(view) == want && !memcmp(view, raw, raw_n));
    CHECK(steps > (int)(2 * k / MIME_VIEW_STEP_BYTES) - 2);  // two passes, a step per 4 KB
    CHECK_EQ(most_holders, 2);          // the message read, the view file written (#849)
    // Ctrl-C half way: STOPPED, the lock released, nothing held.
    memset(&done, 0, sizeof(done));
    CHECK(mail_lock_take());
    most_holders = 0;
    cancel_at = 40;
    CHECK(mime_view_render(&sh, "mail read", MSG, OUT, 0, on_done, &done));
    cancel_at = 0;
    CHECK_EQ(done.calls, 1);
    CHECK_EQ(done.st, MIME_VIEW_STOPPED);
    CHECK(!locked);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    free(raw);
    free(m);
}

TEST(failures_release_the_lock) {
    card();
    memset(&done, 0, sizeof(done));
    said[0] = '\0';
    failed_calls = 0;
    CHECK(mail_lock_take());
    CHECK(!mime_view_render(&sh, "mail read", "/var/no-such.eml", OUT, 0, on_done, &done));
    CHECK(!locked);
    CHECK_EQ(done.calls, 1);
    CHECK_EQ(done.st, MIME_VIEW_FAILED);
    CHECK_EQ(failed_calls, 1);
    CHECK(strstr(said, "mail read: the message isn't on the card") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    // The view file held open by another reader (another session's pager): FS_BUSY.
    static const char m[] = "Subject: s\r\n\r\nx\r\n";
    put_file(OUT, "old", 3);
    fs_file_t held;
    CHECK_EQ(fs_open(&held, &FS_SYSTEM, OUT, FS_O_READ), FS_OK);
    CHECK_EQ(render(m, sizeof(m) - 1, 0), MIME_VIEW_FAILED);
    CHECK(strstr(said, "being read in another session") != NULL);
    CHECK_EQ(failed_calls, 1);
    fs_close(&held);
}

TEST(done_may_start_the_pager) {
    static const char m[] = "Subject: s\r\n\r\nx\r\n";
    card();
    put_file(MSG, m, sizeof(m) - 1);
    memset(&done, 0, sizeof(done));
    done.start_job = true;
    CHECK(mail_lock_take());
    CHECK(mime_view_render(&sh, "mail read", MSG, OUT, 0, on_done, &done));
    CHECK_EQ(done.st, MIME_VIEW_DONE);
    CHECK(sh.job.fn == other_job);         // kept: the render's last step said so
    sh.job.fn = NULL;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
}

// The reader's captured run (shell_capture_call()) has its output piped too, but is no line: the
// job `done` starts (mail reply's quote step) is kept as the render's last step says, to be
// stepped by the capture; a line with stages, below, refuses that.
TEST(a_captured_run_is_no_line) {
    static const char m[] = "Subject: s\r\n\r\nx\r\n";
    card();
    put_file(MSG, m, sizeof(m) - 1);
    piped_out = captured_for_view = true;
    memset(&done, 0, sizeof(done));
    done.start_job = true;
    CHECK(mail_lock_take());
    CHECK(mime_view_render(&sh, "mail reply", MSG, OUT, MIME_VIEW_TEXT_ONLY, on_done, &done));
    CHECK_EQ(done.st, MIME_VIEW_DONE);
    CHECK(sh.job.fn == other_job);          // handed over
    CHECK(!locked);                         // the lock went before `done`
    sh.job.fn = NULL;
    // And with the pager's way in (mail read): the text is for the pager, not the output.
    CHECK(mail_lock_take());
    pager_opened = 0;
    mail_view_open(&sh, MSG, false);
    CHECK_EQ(pager_opened, 1);
    CHECK(!written_n || !strstr(written, "\nx\n"));
    piped_out = captured_for_view = false;
    sh.job.fn = NULL;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
}

// `mail read a 1 | grep x`: the render is a chain's command. Nothing may step it after it ended
// (the use-after-free #467's review found), and its text goes to the output.
TEST(in_a_line_with_stages) {
    size_t n;
    char *m = host_file("mixed.eml", &n);
    card();
    put_file(MSG, m, n);
    free(m);
    static const char *const cases[] = {"ok", "missing", "locked"};
    for (int c = 0; c < 3; c++) {
        as_chain = true;
        piped_out = true;
        space = 300;            // a slow reader: many small writes
        written_n = 0;
        memset(&done, 0, sizeof(done));
        done.start_job = false; // the rule (mime_view.h): no job from done in a line
        CHECK(mail_lock_take());
        fs_file_t held;
        if (c == 2) {
            put_file(OUT, "old", 3);
            CHECK_EQ(fs_open(&held, &FS_SYSTEM, OUT, FS_O_READ), FS_OK);
        }
        mime_view_render(&sh, "mail read", c == 1 ? "/var/none.eml" : MSG, OUT,
                         MIME_VIEW_OUTPUT, on_done, &done);
        if (c == 2)
            fs_close(&held);
        CHECK(!locked);
        CHECK_EQ(done.calls, 1);
        CHECK(chain_cmd == NULL);               // ended, and not stepped after
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        if (c == 0) {
            CHECK_EQ(done.st, MIME_VIEW_DONE);
            char *v = slurp(OUT, NULL);
            CHECK(written && v && !strcmp(written, v));         // all of it, in order
            CHECK(written && strstr(written, "report.pdf"));
            CHECK(v && steps > (int)(strlen(v) / 150));     // 150 bytes a step at most
            free(v);
        } else {
            CHECK_EQ(done.st, MIME_VIEW_FAILED);
        }
        sh.job.fn = NULL;
        (void)cases;
    }
    as_chain = false;
    piped_out = false;
    space = 4096;
}

// `x | mail read a 1`: last in a chain, its output not piped, but still a line: mail_view_open
// writes the text out instead of starting the pager; and a `done` that starts a job anyway can't
// make the chain step a freed render.
TEST(last_in_a_chain) {
    static const char m[] = "Subject: s\r\n\r\nbody text\r\n";
    card();
    put_file(MSG, m, sizeof(m) - 1);
    sh.job.chain = (struct chain *)&chain_tag;  // any non-NULL: a line of several commands
    as_chain = true;
    written_n = 0;
    pager_opened = 0;
    CHECK(mail_lock_take());
    mail_view_open(&sh, MSG, false);
    CHECK(!locked);
    CHECK_EQ(pager_opened, 0);
    CHECK(written && strstr(written, "\nbody text\n"));
    CHECK(chain_cmd == NULL);
    // A done that breaks the rule and starts a job: the command still ends.
    memset(&done, 0, sizeof(done));
    done.start_job = true;
    CHECK(mail_lock_take());
    mime_view_render(&sh, "mail read", MSG, OUT, 0, on_done, &done);
    CHECK_EQ(done.st, MIME_VIEW_DONE);
    CHECK(chain_cmd == NULL);               // ended: never stepped again
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    sh.job.fn = NULL;
    sh.job.chain = NULL;
    as_chain = false;
}

// Ctrl-C while the text goes out: the lock was already given back; nothing held after.
TEST(output_cancelled) {
    static const char m[] = "Subject: s\r\n\r\nlong enough text to need several writes\r\n";
    card();
    put_file(MSG, m, sizeof(m) - 1);
    memset(&done, 0, sizeof(done));
    space = 130;
    written_n = 0;
    CHECK(mail_lock_take());
    cancel_at = 5;
    mime_view_render(&sh, "mail read", MSG, OUT, MIME_VIEW_OUTPUT, on_done, &done);
    cancel_at = 0;
    space = 4096;
    CHECK(!locked);
    CHECK_EQ(done.st, MIME_VIEW_STOPPED);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
}

TEST(a_view_file_per_shell) {
    static shell_t a, b;
    char pa[MIME_VIEW_PATH_MAX], pb[MIME_VIEW_PATH_MAX], pa2[MIME_VIEW_PATH_MAX];
    mime_view_path(&a, pa);
    mime_view_path(&b, pb);
    mime_view_path(&a, pa2);
    CHECK(strcmp(pa, pb) != 0);
    CHECK(!strcmp(pa, pa2));
    CHECK(!strncmp(pa, "/var/tmp/65534/mail-view-", 25));    // a shell of no user: nobody's
}

// A line that acted as root had its own file: neither user's next view is in the other's, and when the
// session ends both go, each from where it was made (docs/design/sudo.md §5.1).
TEST(a_view_file_for_each_user_a_shell_acts_as) {
    card();
    static const shell_io_t io = {.name = "ssh"};
    static shell_t s;
    s.io = &io;
    s.login_uid = SHELL_UID_NOBODY;                     // the stand-in files_cred_of() knows two
    char own[MIME_VIEW_PATH_MAX], roots[MIME_VIEW_PATH_MAX], again[MIME_VIEW_PATH_MAX];
    CHECK(mime_view_path(&s, own));
    s.job.elevated = true;
    CHECK(mime_view_path(&s, roots));
    CHECK(!strncmp(roots, "/var/tmp/0/mail-view-", 21));
    CHECK(mime_view_path(&s, again) && !strcmp(again, roots));
    s.job.elevated = false;
    CHECK(mime_view_path(&s, again) && !strcmp(again, own));
    fs_mkdir(&FS_SYSTEM, "/var/tmp/0");
    put_file(roots, "root's mail", 11);
    put_file(own, "own mail", 8);
    mime_view_forget(&s);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, roots, &st), FS_NOENT);
    CHECK_EQ(fs_stat(&FS_SYSTEM, own, &st), FS_NOENT);
}

// #530 (F032): slots are held by live shells. When every one is taken, a new shell is refused
// (it used to take the next slot round, possibly one whose pager still had the file open); a
// shell that ends gives its slot back (and its file goes), and the next shell gets that one.
TEST(view_slots_are_given_back_not_taken) {
    enum { MANY = 2 * SHELL_MAX_SHELLS + 1 };
    card();
    static shell_t shells[MANY];
    char path[MANY][MIME_VIEW_PATH_MAX];
    unsigned got = 0;
    while (got < MANY && mime_view_path(&shells[got], path[got]))
        got++;
    CHECK(got >= 2 && got < MANY);                         // others' slots (earlier tests) count
    CHECK(!path[got][0]);                               // refused: nothing to write to
    put_file(path[1], "another session's view", 22);
    fs_file_t open_view;
    CHECK_EQ(fs_open(&open_view, &FS_SYSTEM, path[1], FS_O_READ), FS_OK);   // its pager has it open
    put_file(path[0], "the first's view", 16);
    mime_view_forget(&shells[0]);                       // the first session ended
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, path[0], &st), FS_NOENT);     // its text isn't left behind
    char again[MIME_VIEW_PATH_MAX];
    CHECK(mime_view_path(&shells[got], again));
    CHECK(!strcmp(again, path[0]) && strcmp(again, path[1]) != 0);
    fs_close(&open_view);
    for (unsigned i = 1; i <= got; i++)
        mime_view_forget(&shells[i]);
}

// #530 (F055): a multipart marked as an attachment is listed, never the text shown or quoted.
TEST(an_attached_multipart_is_not_the_text) {
    static const char attached[] =
        "Subject: a\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"o\"\r\n\r\n"
        "--o\r\nContent-Type: multipart/alternative; boundary=\"i\"\r\n"
        "Content-Disposition: attachment; filename=\"inner.txt\"\r\n\r\n"
        "--i\r\nContent-Type: text/plain\r\n\r\nAttached text\r\n--i--\r\n--o--\r\n";
    CHECK_EQ(render(attached, sizeof(attached) - 1, MIME_VIEW_TEXT_ONLY), MIME_VIEW_NO_TEXT);
    LACKS("Attached text");
    static const char with_text[] =
        "Subject: b\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"o\"\r\n\r\n"
        "--o\r\nContent-Type: multipart/alternative; boundary=\"i\"\r\n"
        "Content-Disposition: attachment\r\n\r\n"
        "--i\r\nContent-Type: text/plain\r\n\r\nAttached text\r\n--i--\r\n"
        "--o\r\nContent-Type: text/plain\r\n\r\nSibling text\r\n--o--\r\n";
    CHECK_EQ(render(with_text, sizeof(with_text) - 1, MIME_VIEW_TEXT_ONLY), MIME_VIEW_DONE);
    HAS("Sibling text");
    LACKS("Attached text");
}

// The render's calls go as its shell (files_cred()): a view file where only the console may
// write (the protected /var/conf, never a slot's path) is refused to an SSH shell's render and
// made for the console's. The slots' /var/tmp takes either.
TEST(the_view_file_goes_as_the_shell) {
    card();
    static const char m[] = "Subject: s\r\n\r\nthe text\r\n";
    static const char conf_out[] = "/var/conf/mail-view-x.txt";
    fs_stat_t st;
    if (fs_stat(&FS_SYSTEM, "/var/conf", &st) != FS_OK)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf"), FS_OK);
    put_file(MSG, m, sizeof(m) - 1);
    static const shell_io_t console_io = {.name = "console", .console = true};
    shell_t user = {0}, console = {.io = &console_io};
    shell_t *as[2] = {&user, &console};
    for (int k = 0; k < 2; k++) {
        memset(&done, 0, sizeof(done));
        said[0] = '\0';
        failed_calls = 0;
        CHECK(mail_lock_take());
        mime_view_render(as[k], "mail read", MSG, conf_out, 0, on_done, &done);
        no_holds_left();
        CHECK(!locked);
        CHECK_EQ(done.calls, 1);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        char *text = slurp(conf_out, NULL);
        if (k == 0) {
            CHECK_EQ(done.st, MIME_VIEW_FAILED);
            CHECK(strstr(said, "mail read: the view file can't be written") != NULL);
            CHECK_EQ(failed_calls, 1);
            CHECK(text == NULL);
        } else {
            CHECK_EQ(done.st, MIME_VIEW_DONE);
            CHECK_EQ(failed_calls, 0);
            CHECK(text && strstr(text, "the text") != NULL);
        }
        free(text);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, conf_out), FS_OK);
    CHECK_EQ(render(m, sizeof(m) - 1, 0), MIME_VIEW_DONE);     // an SSH shell's, in /var/tmp
    HAS("the text");
}

// The view file of a shell is in its user's /var/tmp/<uid>; one that another user made first
// (another owner, or open to all) isn't written into.
TEST(a_staging_directory_of_another_user_is_refused) {
    card();
    static const char m[] = "Subject: s\r\n\r\nthe text\r\n";
    put_file(MSG, m, sizeof(m) - 1);
    static shell_t other;
    char out[MIME_VIEW_PATH_MAX];
    CHECK(mime_view_path(&other, out));
    CHECK(!strncmp(out, "/var/tmp/65534/", 15));
    fs_mkdir(&FS_SYSTEM, "/var/tmp/65534");
    for (int k = 0; k < 2; k++) {
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/tmp/65534", k ? FS_UID_NOBODY : 1000, 1000), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/65534", k ? 0777 : 0700), FS_OK);
        memset(&done, 0, sizeof(done));
        said[0] = '\0';
        failed_calls = 0;
        CHECK(mail_lock_take());
        mime_view_render(&other, "mail read", MSG, out, 0, on_done, &done);
        no_holds_left();
        CHECK(!locked);
        CHECK_EQ(done.st, MIME_VIEW_FAILED);
        CHECK(strstr(said, "the view file can't be written") != NULL);
        char *text = slurp(out, NULL);
        CHECK(text == NULL);
        free(text);
    }
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/65534", 0700), FS_OK);   // theirs and private
    memset(&done, 0, sizeof(done));
    CHECK(mail_lock_take());
    mime_view_render(&other, "mail read", MSG, out, 0, on_done, &done);
    no_holds_left();
    CHECK_EQ(done.st, MIME_VIEW_DONE);
}

TEST_MAIN(
    RUN(plain);
    RUN(alternative_shows_the_plain_text);
    RUN(html_only);
    RUN(mixed_lists_the_attachments);
    RUN(nested_picks_through_alternative);
    RUN(rfc2231_and_encoded_subject);
    RUN(rfc822_listed_not_opened);
    RUN(other_fixtures);
    RUN(decodes_qp_base64_charsets);
    RUN(hostile_bytes_are_made_safe);
    RUN(text_only);
    RUN(header_only);
    RUN(folded_and_long_header_fields);
    RUN(large_message_in_steps);
    RUN(failures_release_the_lock);
    RUN(done_may_start_the_pager);
    RUN(a_captured_run_is_no_line);
    RUN(in_a_line_with_stages);
    RUN(last_in_a_chain);
    RUN(output_cancelled);
    RUN(a_view_file_per_shell);
    RUN(a_view_file_for_each_user_a_shell_acts_as);
    RUN(view_slots_are_given_back_not_taken);
    RUN(an_attached_multipart_is_not_the_text);
    RUN(the_view_file_goes_as_the_shell);
    RUN(a_staging_directory_of_another_user_is_refused);
)
