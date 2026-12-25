// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mail_save.c: `mail save` through the file layer over its card in memory
// (src/fs/fs_mem.c; over ext4 as its twin) with the real staging helper: the bytes saved (base64, quoted-printable, as
// sent), the name (hostile ones made one safe component in the account's directory), numbered
// names and -f, a forwarded message whole, refusals, Ctrl-C leaving nothing, the lock released
// on every path, the shell's cred.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs_backend.h"
#include "fs/fs_mem.h"
#include "mail/mail_cmd.h"
#include "mail/mail_read.h"
#include "mail/mail_save.h"
#include "mail/mailpath.h"
#include "mail/mime.h"
#include "fs_own.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif
#include "test.h"

// --- what mail_save.c needs from the rest of SOS ----------------------------------------------------

static bool locked;
bool mail_lock_take(void) {
    if (locked)
        return false;
    locked = true;
    return true;
}
void mail_lock_release(void) {
    CHECK(locked);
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

// The card (files.c's, #446): a generation the test can bump, as a pull and put back would.
static uint32_t card_gen = 1;
static int change_card_at;              // bump the generation at this step (0: never)
files_card_t files_card(void) {
    return card_gen;
}
bool files_card_changed(files_card_t card) {
    return card != card_gen;
}
// files.c's rule: root's cred for root, else the account's owner (alice, uid 1000: the account `a`
// is hers, and saves go into her own /var/mail/1000).
static const fs_cred_t ALICE = {.uid = 1000, .gid = 1000};
const fs_cred_t *files_cred(const shell_t *sh) {
    return shell_is_root(sh) ? &FS_ROOT : &ALICE;
}
// mail_cmd.c's resolver (the account `a` is uid 1000's, whoever asks), and files.c's user table
// that mailpath.c asks about.
bool mail_ref_for(shell_t *sh, const char *cmd, const char *spec, mail_ref_t *ref) {
    (void)cmd;
    CHECK(mail_ref_make(1000, spec, ref) == NULL);
    ref->who = files_cred(sh);
    return true;
}
bool mail_name_ok(const char *name) {                   // account.c's rule, for these names
    return name[0] != '\0' && strlen(name) <= 16;
}
const fs_cred_t *files_cred_own(uint16_t uid) {
    (void)uid;
    return &ALICE;
}
const char *files_user_name(uint16_t uid) {
    (void)uid;
    return NULL;
}
int files_user_uid(const char *name) {
    (void)name;
    return -1;
}
// The files holds (tests/stub_sdcard_gen.c) count on sdcard_generation(): with holds_see_swap
// they see the change too, as on the board; without, only the save's own releases (#849).
extern int stub_holders, stub_bad_releases;
static bool holds_see_swap;
static int most_holders;                // the most holds at once in a save
uint32_t sdcard_generation(void) {
    return holds_see_swap ? card_gen : 1;
}

static int steps, cancel_at;
static int make_at;                     // make make_path at this step (0: never)
static const char *make_path;
static void put_file(const char *path, const void *data, size_t n);
void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    steps = 0;
    while (true) {
        steps++;
        if (change_card_at && steps == change_card_at)
            card_gen++;
        if (make_at && steps == make_at)
            put_file(make_path, "theirs", 6);   // another shell, between steps
        bool cancel = cancel_at && steps == cancel_at;
        bool more = step(sh, arg, cancel);
        if (stub_holders > most_holders)
            most_holders = stub_holders;
        if (!more || cancel)
            return;
    }
}

// mail_read.c's lookup: the message file the test put there (or a refusal).
static const char *msg_for_lookup = "/var/mail/1000/a/cur/1.7.sos:2,";
static bool lookup_header_only;
bool mail_msg_path(shell_t *sh, const char *cmd, const char *account, const char *number,
                   const char *folder, char *out, size_t cap, bool *header_only) {
    (void)account, (void)folder;
    CHECK(locked);                      // under the lock
    if (strcmp(number, "1")) {
        shell_eprintf(sh, "%s: no message %s\n", cmd, number);
        shell_job_failed(sh);
        return false;
    }
    snprintf(out, cap, "%s", msg_for_lookup);
    *header_only = lookup_header_only;
    return true;
}

// --- a card ---------------------------------------------------------------------------------------

static bool card_made;
static shell_t sh;

// The layer's backend with the card it has: it is never mounted again here, so a swap the test
// acts out (card_gen) is seen by mail_save.c and the holds, as before, while the layer still
// sees the one mount (on the board both would see a new mount).
static fs_card_t one_mount(void) {
    return 1;
}
static fs_backend_t layer_backend;

// What is written through the layer: how many writes, and how many were neither a whole 4 KB
// piece at a multiple of 4 KB nor the file's last.
#define PIECE 4096u
static unsigned writes, odd_writes;
static bool last_was_odd;
static fs_err_t seen_write(fs_file_store_t *f, const void *buf, size_t n, size_t *put) {
    writes++;
    odd_writes += last_was_odd;             // the one before wasn't the last after all
    last_was_odd = n != PIECE;
    CHECK_EQ(fs_mem_backend.tell(f) % PIECE, 0u);
    return fs_mem_backend.write(f, buf, n, put);
}

static void card(void) {
    if (!card_made) {
        card_made = true;
        fs_mem_reset();
        fs_mem_set_capacity(4u << 20);
        layer_backend = fs_mem_backend;
        layer_backend.card_id = one_mount;
        layer_backend.write = seen_write;
        fs_init(&layer_backend);            // stage.c's calls go through the layer to this card
        CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/1000"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/1000/a"), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/1000/a/cur"), FS_OK);
        own_paths(1000, "/var/mail/1000", "/var/mail/1000/a", "/var/mail/1000/a/cur", NULL);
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

static unsigned count_dir(const char *dir) {
    fs_dir_t d;
    static fs_stat_t st;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static void clear_dir(const char *dir) {
    fs_dir_t d;
    static fs_stat_t st;
    char path[300];
    for (bool more = true; more;) {
        more = false;
        if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
            return;
        if (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
            snprintf(path, sizeof(path), "%s/%s", dir, st.name);
            more = true;
        }
        fs_closedir(&d);
        if (more)
            CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
    }
}

// Save part `part` of `msg` (stored as message 1); what was said in `said`.
static bool save(const char *msg, const char *part, bool force) {
    card();
    put_file(msg_for_lookup, msg, strlen(msg));
    said[0] = '\0';
    failed_calls = 0;
    most_holders = 0;
    mail_save_cmd(&sh, "a", "1", part, force, NULL);
    CHECK_EQ(stub_holders, 0);              // every hold given back, once (#849)
    CHECK_EQ(stub_bad_releases, 0);
    CHECK(!locked);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    char stage[STAGE_DIR_MAX];              // the shell's own staging directory
    stage_user_dir(files_cred(&sh), stage, sizeof(stage));
    if (holds_see_swap)                     // the stage saw the swap too: another card's .new
        clear_dir(stage);                   // is left alone (#446); here it is the same disk
    CHECK_EQ(count_dir(stage), 0u);         // nothing left in the stage
    return failed_calls == 0;
}

#define SAVED "/var/mail/1000/_saved/a/"

static const char mixed[] =
    "Subject: m\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n"
    "--b\r\nContent-Type: text/plain\r\n\r\nHi.\r\n"
    "--b\r\nContent-Type: application/pdf\r\nContent-Transfer-Encoding: base64\r\n"
    "Content-Disposition: attachment; filename=\"report.pdf\"\r\n\r\n"
    "JVBERi0xLjQKAAEC/w==\r\n"
    "--b\r\nContent-Type: text/plain; name=\"note.txt\"\r\n"
    "Content-Transfer-Encoding: quoted-printable\r\n\r\ncaf=E9 =\r\nsoft\r\n"
    "--b\r\nContent-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=\"../../sys/evil\"\r\n\r\nraw bytes\r\n"
    "--b\r\nContent-Type: image/png\r\nContent-Transfer-Encoding: base64\r\n\r\niVBORw==\r\n"
    "--b\r\nContent-Type: message/rfc822\r\n\r\nSubject: inner\r\n\r\ninner body\r\n"
    "--b--\r\n";

// --- tests ------------------------------------------------------------------------------------------

TEST(numbered_names) {
    char out[MIME_SAVE_NAME_MAX + 8];
    mail_save_numbered("report.pdf", 2, out, sizeof(out));
    CHECK(!strcmp(out, "report-2.pdf"));
    mail_save_numbered("notes", 13, out, sizeof(out));
    CHECK(!strcmp(out, "notes-13"));
    mail_save_numbered("a.tar.gz", 3, out, sizeof(out));
    CHECK(!strcmp(out, "a.tar-3.gz"));
    mail_save_numbered("x.averyveryverylongtail", 2, out, sizeof(out));
    CHECK(!strcmp(out, "x.averyveryverylongtail-2"));
    char small[11];                     // 3 bytes of stem: one é, not one and a half
    mail_save_numbered("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9.pdf", 99, small, sizeof(small));
    CHECK(!strcmp(small, "\xc3\xa9-99.pdf"));       // cut on a character boundary
}

TEST(base64_attachment) {
    CHECK(save(mixed, "2", false));
    size_t n;
    char *b = slurp(SAVED "report.pdf", &n);
    static const unsigned char want[] = {'%', 'P', 'D', 'F', '-', '1', '.', '4', '\n', 0, 1, 2, 0xff};
    CHECK(b && n == sizeof(want) && !memcmp(b, want, n));
    CHECK(strstr(said, "part 2, 13 bytes, written to /var/mail/1000/_saved/a/report.pdf") != NULL);
    free(b);
    CHECK(steps >= 3);
}

TEST(quoted_printable_bytes_as_sent) {
    CHECK(save(mixed, "3", false));
    char *b = slurp(SAVED "note.txt", NULL);
    CHECK(b && !strcmp(b, "caf\xe9 soft"));         // the bytes: no charset conversion
    free(b);
}

TEST(hostile_name_stays_in_the_directory) {
    CHECK(save(mixed, "4", false));
    char *b = slurp(SAVED "evil", NULL);
    CHECK(b && !strcmp(b, "raw bytes"));
    free(b);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, "/sys/evil", &fi) != FS_OK);
}

TEST(no_name_and_rfc822) {
    CHECK(save(mixed, "5", false));
    char *png = slurp(SAVED "part-5.png", NULL);
    CHECK(png != NULL);
    free(png);
    CHECK(save(mixed, "6", false));
    char *b = slurp(SAVED "part-6.eml", NULL);
    CHECK(b && !strcmp(b, "Subject: inner\r\n\r\ninner body"));
    free(b);
}

TEST(existing_names_are_numbered_and_f_replaces) {
    clear_dir("/var/mail/1000/_saved/a");
    CHECK(save(mixed, "2", false));
    CHECK(save(mixed, "2", false));
    CHECK(save(mixed, "2", false));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, SAVED "report-2.pdf", &fi) == FS_OK);
    CHECK(fs_stat(&FS_SYSTEM, SAVED "report-3.pdf", &fi) == FS_OK);
    put_file(SAVED "report.pdf", "old", 3);
    CHECK(save(mixed, "2", true));
    CHECK_EQ(fs_stat(&FS_SYSTEM, SAVED "report.pdf", &fi), FS_OK);
    CHECK_EQ(fi.size, 13u);
    CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 3u);
    // Every number taken: refused, nothing written.
    for (unsigned k = 4; k <= 99; k++) {
        char p[64];
        snprintf(p, sizeof(p), SAVED "report-%u.pdf", k);
        put_file(p, "x", 1);
    }
    CHECK(!save(mixed, "2", false));
    CHECK(strstr(said, "no free name") != NULL);
    clear_dir("/var/mail/1000/_saved/a");
}

TEST(refusals) {
    CHECK(!save(mixed, "9", false));
    CHECK(strstr(said, "has no part 9") != NULL);
    static const char nested[] =
        "Content-Type: multipart/mixed; boundary=o\r\n\r\n--o\r\n"
        "Content-Type: multipart/alternative; boundary=i\r\n\r\n--i\r\n\r\nx\r\n--i--\r\n--o--\r\n";
    CHECK(!save(nested, "1", false));
    CHECK(strstr(said, "part 1 holds other parts") != NULL);
    static const char *const bad[] = {"", "x", "1..2", ".1", "1.", "1/2", "-1"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!save(mixed, bad[i], false));
        CHECK(strstr(said, "not a part number") != NULL);
    }
    lookup_header_only = true;
    CHECK(!save(mixed, "2", false));
    CHECK(strstr(said, "only that message's header") != NULL);
    lookup_header_only = false;
    said[0] = '\0';
    failed_calls = 0;
    mail_save_cmd(&sh, "a", "7", "2", false, NULL);
    CHECK(!locked);
    CHECK(strstr(said, "no message 7") != NULL);
    // Busy: another mail command holds the lock.
    locked = true;
    said[0] = '\0';
    mail_save_cmd(&sh, "a", "1", "2", false, NULL);
    CHECK(strstr(said, "busy") != NULL);
    locked = false;
}

// A 200 KB part as message 1.
static char *big_message(size_t n, size_t *len) {
    char *m = malloc(n + 512);
    size_t k = (size_t)snprintf(m, 512, "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n"
                                "Content-Type: application/octet-stream\r\n"
                                "Content-Disposition: attachment; filename=big.bin\r\n\r\n");
    for (size_t i = 0; i < n; i++)
        m[k++] = (char)('a' + i % 26);
    k += (size_t)snprintf(m + k, 64, "\r\n--b--\r\n");
    m[k] = '\0';
    *len = k;
    return m;
}

TEST(ctrl_c_leaves_nothing) {
    size_t n = 200 * 1024, len;
    char *m = big_message(n, &len);
    clear_dir("/var/mail/1000/_saved/a");
    CHECK(save(m, "1", false));             // a whole run: how many steps
    CHECK_EQ(most_holders, 2);              // the message read and the stage written (#849)
    int total = steps;
    clear_dir("/var/mail/1000/_saved/a");
    // The find pass reads MAIL_SAVE_STEP_BYTES a step; the step after the last read opens the
    // stage; the last step commits it.
    int open_at = (int)((len + MAIL_SAVE_STEP_BYTES - 1) / MAIL_SAVE_STEP_BYTES) + 1;
    const int at[] = {1, open_at - 1, open_at, open_at + 1, open_at + 2, (open_at + total) / 2,
                      total - 1, total};
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        cancel_at = at[i];
        CHECK(!save(m, "1", false));
        cancel_at = 0;
        fs_stat_t fi;
        CHECK(fs_stat(&FS_SYSTEM, SAVED "big.bin", &fi) != FS_OK);
        CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 0u);
    }
    CHECK(save(m, "1", false));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, SAVED "big.bin", &fi) == FS_OK && fi.size == n);
    clear_dir("/var/mail/1000/_saved/a");
    free(m);
}

// A file made at the chosen name during the copy (another shell): without -f it is kept and the
// save refused; with -f it is replaced (#556).
TEST(a_name_taken_during_the_save_is_kept) {
    size_t len;
    char *m = big_message(200 * 1024, &len);
    clear_dir("/var/mail/1000/_saved/a");
    int open_at = (int)((len + MAIL_SAVE_STEP_BYTES - 1) / MAIL_SAVE_STEP_BYTES) + 1;
    make_path = SAVED "big.bin";
    make_at = open_at + 2;
    CHECK(!save(m, "1", false));
    CHECK(strstr(said, SAVED "big.bin appeared while saving: kept") != NULL);
    char *b = slurp(SAVED "big.bin", NULL);
    CHECK(b && !strcmp(b, "theirs"));
    free(b);
    CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 1u);
    CHECK(save(m, "1", true));              // -f replaces it
    make_at = 0;
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, SAVED "big.bin", &fi) == FS_OK && fi.size == 200 * 1024);
    CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 1u);
    clear_dir("/var/mail/1000/_saved/a");
    free(m);
}

// A full card: refused with a reason, nothing left in _saved or the stage.
TEST(card_full) {
    size_t len;
    char *m = big_message(200 * 1024, &len);
    card();
    put_file(msg_for_lookup, m, len);
    uint64_t total, room;
    CHECK_EQ(fs_space(&total, &room), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/filler", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_seek(&f, room - 64 * 1024), FS_OK);    // 64 KB left: not enough
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!save(m, "1", false));
    CHECK(strstr(said, "mail save: can't write on the card: the card is full\n") != NULL);
    CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 0u);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/filler"), FS_OK);
    free(m);
}

// A write or a rename the card refuses, with its reason (#1371), and nothing left.
TEST(a_refused_write_says_the_cards_reason) {
    size_t len;
    char *m = big_message(8 * 1024, &len);
    static const struct {
        fs_err_t err;
        const char *words;
    } c[] = {
        {FS_ROFS, "mail save: can't write on the card: the card is read-only after an error: "
                  "sd unmount, then sd mount\n"},
        {FS_NOMEM, "mail save: can't write on the card: not enough memory for the file system\n"},
    };
    for (size_t i = 0; i < 2 * sizeof(c) / sizeof(c[0]); i++) {
        size_t k = i / 2;
        card();
        (void)save(m, "1", false);              // the directories made
        clear_dir("/var/mail/1000/_saved/a");
        fs_mem_fail(i % 2 ? FS_MEM_RENAME : FS_MEM_WRITE, i % 2 ? 1 : 2, c[k].err);
        CHECK(!save(m, "1", false));            // (the 1st write is save()'s own, the message)
        fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        CHECK(strstr(said, c[k].words) != NULL);
        CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 0u);
    }
    free(m);
}

// --- the part reaches the card in whole pieces --------------------------------------------------

typedef enum { AS_IS, QP, BASE64 } enc_t;

// Message 1 with a part of `n` bytes (`data`), encoded as `enc`, named big.bin.
static char *encoded_message(enc_t enc, const uint8_t *data, size_t n) {
    static const char *const cte[] = {"8bit", "quoted-printable", "base64"};
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *m = malloc(4 * n + 1024);
    size_t k = (size_t)sprintf(m, "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n"
                               "Content-Type: application/octet-stream\r\n"
                               "Content-Transfer-Encoding: %s\r\n"
                               "Content-Disposition: attachment; filename=big.bin\r\n\r\n",
                               cte[enc]);
    if (enc == AS_IS) {
        memcpy(m + k, data, n);
        k += n;
    } else if (enc == QP) {
        for (size_t i = 0; i < n; i++) {
            if (data[i] > ' ' && data[i] < 127 && data[i] != '=')
                m[k++] = (char)data[i];
            else
                k += (size_t)sprintf(m + k, "=%02X", data[i]);
            if (i % 24 == 23)
                k += (size_t)sprintf(m + k, "=\r\n");
        }
    } else {
        for (size_t i = 0; i < n; i += 3) {
            unsigned v = (unsigned)data[i] << 16 | (i + 1 < n ? (unsigned)data[i + 1] << 8 : 0) |
                         (i + 2 < n ? data[i + 2] : 0u);
            m[k++] = b64[v >> 18];
            m[k++] = b64[v >> 12 & 63];
            m[k++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
            m[k++] = i + 2 < n ? b64[v & 63] : '=';
            if (i % 57 == 54)
                k += (size_t)sprintf(m + k, "\r\n");
        }
    }
    sprintf(m + k, "\r\n--b--\r\n");
    return m;
}

// `n` bytes: any value for the encoded parts, no NUL, CR, LF or '-' for the one as it is.
static uint8_t *some_bytes(enc_t enc, size_t n) {
    uint8_t *d = malloc(n + 1);
    uint32_t x = 12345;
    for (size_t i = 0; i < n; i++) {
        x = x * 1103515245u + 12345u;
        d[i] = enc == AS_IS ? (uint8_t)('0' + (x >> 16) % 64) : (uint8_t)(x >> 16);
    }
    return d;
}

TEST(written_in_whole_pieces) {
    static const size_t sizes[] = {0, 1, 95, PIECE - 1, PIECE, PIECE + 1, 3 * PIECE,
                                   3 * PIECE + 97, 50000};
    for (enc_t enc = AS_IS; enc <= BASE64; enc++) {
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            size_t n = sizes[i], got = 0;
            uint8_t *d = some_bytes(enc, n);
            char *m = encoded_message(enc, d, n);
            writes = odd_writes = 0;
            last_was_odd = false;
            CHECK(save(m, "1", true));
            CHECK_EQ(writes, (n + PIECE - 1) / PIECE);
            CHECK_EQ(odd_writes, 0u);
            char *b = slurp(SAVED "big.bin", &got);
            CHECK(b && got == n && !memcmp(b, d, n));
            free(b);
            free(m);
            free(d);
        }
    }
    clear_dir("/var/mail/1000/_saved/a");
}

// Each write of a base64 part refused in turn, the rest at the end too, and the save stopped at
// each step: nothing left, and an old file with -f as it was.
TEST(a_gathered_part_fails_whole) {
    size_t n = 2 * PIECE + 100;
    uint8_t *d = some_bytes(BASE64, n);
    char *m = encoded_message(BASE64, d, n);
    clear_dir("/var/mail/1000/_saved/a");
    CHECK(save(m, "1", false));
    int total = steps;
    put_file(SAVED "big.bin", "old", 3);
    for (int i = 1; i <= 3 + total; i++) {
        if (i <= 3)
            fs_mem_fail(FS_MEM_WRITE, (unsigned)i, FS_NOSPC);
        else
            cancel_at = i - 3;
        CHECK(!save(m, "1", true));
        fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
        cancel_at = 0;
        if (i <= 3)
            CHECK(strstr(said, "can't write on the card: the card is full\n") != NULL);
        char *b = slurp(SAVED "big.bin", NULL);
        CHECK(b && !strcmp(b, "old"));
        free(b);
        CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 1u);
    }
    clear_dir("/var/mail/1000/_saved/a");
    free(m);
    free(d);
}

#ifdef SOS_EXT4_TWIN_TEST
// What the card is asked to write for 192 KB of base64: far from one write per 96 bytes.
TEST(card_writes) {
    size_t n = 192 * 1024;
    uint8_t *d = some_bytes(BASE64, n);
    char *m = encoded_message(BASE64, d, n);
    (void)save(m, "1", true);               // the directories made
    put_file(msg_for_lookup, m, strlen(m));
    fs_mem_ext4_record();
    failed_calls = 0;
    CHECK(mail_lock_take());
    mail_save_start(&sh, files_cred(&sh), msg_for_lookup, "1", true, "/var/mail/1000/_saved/a");
    fs_sync_all();
    printf("192 KB of base64: %u card writes\n", fs_mem_ext4_recorded());
    CHECK(fs_mem_ext4_recorded() < 150);
    CHECK_EQ(failed_calls, 0);
    size_t got = 0;
    char *b = slurp(SAVED "big.bin", &got);
    CHECK(b && got == n && !memcmp(b, d, n));
    free(b);
    clear_dir("/var/mail/1000/_saved/a");
    free(m);
    free(d);
}
#endif

// Past the walker's limits: an opaque container is refused, not saved as a raw blob.
TEST(opaque_and_unknown_encoding) {
    char m[2048];
    size_t k = 0;
    for (int i = 0; i < 10; i++)
        k += (size_t)snprintf(m + k, sizeof(m) - k, "Content-Type: multipart/mixed; boundary=d%d\r\n"
                              "\r\n--d%d\r\n", i, i);
    k += (size_t)snprintf(m + k, sizeof(m) - k, "\r\ndeep\r\n");
    for (int i = 9; i >= 0; i--)
        k += (size_t)snprintf(m + k, sizeof(m) - k, "--d%d--\r\n", i);
    CHECK(!save(m, "1.1.1.1.1.1.1.1", false));
    CHECK(strstr(said, "weren't opened") != NULL);
    static const char x[] =
        "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n\r\nhi\r\n--b\r\n"
        "Content-Type: application/octet-stream\r\nContent-Transfer-Encoding: x-uuencode\r\n"
        "Content-Disposition: attachment; filename=u.bin\r\n\r\nbegin 644 u\r\n--b--\r\n";
    CHECK(save(x, "2", false));
    CHECK(strstr(said, "(saved as sent: unknown encoding)") != NULL);
    char *b = slurp(SAVED "u.bin", NULL);
    CHECK(b && !strcmp(b, "begin 644 u"));
    free(b);
    clear_dir("/var/mail/1000/_saved/a");
}

// The save's calls go as its shell (files_cred()): into a directory only the console may change
// (the protected /var/conf, never mail save's own /var/mail/_saved), an SSH shell's save makes
// nothing and the console's writes the part, through /var/conf's own staging directory.
TEST(a_save_goes_as_its_shell) {
    card();
    put_file(msg_for_lookup, mixed, strlen(mixed));
    static const shell_io_t console_io = {.name = "console", .console = true};
    shell_t user = {0}, console = {.io = &console_io};
    shell_t *as[2] = {&user, &console};
    for (int k = 0; k < 2; k++) {
        said[0] = '\0';
        failed_calls = 0;
        CHECK(mail_lock_take());
        mail_save_start(as[k], files_cred(as[k]), msg_for_lookup, "2", false, "/var/conf/saved");
        CHECK(!locked);
        CHECK_EQ(stub_holders, 0);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        fs_stat_t fi;
        if (k == 0) {
            CHECK_EQ(failed_calls, 1);
            CHECK(strstr(said, "mail save: can't make the directory for saved parts") != NULL);
            CHECK(fs_stat(&FS_SYSTEM, "/var/conf/saved", &fi) != FS_OK);
        } else {
            CHECK_EQ(failed_calls, 0);
            CHECK(strstr(said, "written to /var/conf/saved/report.pdf") != NULL);
            CHECK(fs_stat(&FS_SYSTEM, "/var/conf/saved/report.pdf", &fi) == FS_OK && fi.size == 13);
        }
    }
    CHECK_EQ(count_dir("/var/conf/tmp"), 0u);   // nothing left in its stage
    clear_dir("/var/conf/saved");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/conf/saved"), FS_OK);
}

// A card pulled and put back during a save: it stops with the reason, nothing written.
TEST(card_changed) {
    size_t len;
    char *m = big_message(200 * 1024, &len);
    int open_at = (int)((len + MAIL_SAVE_STEP_BYTES - 1) / MAIL_SAVE_STEP_BYTES) + 1;
    const int at[] = {2, open_at, open_at + 3};      // finding, opening, copying
    for (size_t i = 0; i < 2 * sizeof(at) / sizeof(at[0]); i++) {
        holds_see_swap = i >= sizeof(at) / sizeof(at[0]);  // both ways the holds end (#849)
        change_card_at = at[i % (sizeof(at) / sizeof(at[0]))];
        CHECK(!save(m, "1", false));
        change_card_at = 0;
        CHECK(strstr(said, "the card changed") != NULL);
        CHECK_EQ(count_dir("/var/mail/1000/_saved/a"), 0u);
    }
    holds_see_swap = false;
    free(m);
}

#ifdef SOS_EXT4_TWIN_TEST
#define RUN_CARD_WRITES() RUN(card_writes)
#else
#define RUN_CARD_WRITES() (void)0
#endif

TEST_MAIN(
    RUN(numbered_names);
    RUN(base64_attachment);
    RUN(quoted_printable_bytes_as_sent);
    RUN(hostile_name_stays_in_the_directory);
    RUN(no_name_and_rfc822);
    RUN(existing_names_are_numbered_and_f_replaces);
    RUN(refusals);
    RUN(ctrl_c_leaves_nothing);
    RUN(a_name_taken_during_the_save_is_kept);
    RUN(card_full);
    RUN(a_refused_write_says_the_cards_reason);
    RUN(card_changed);
    RUN(opaque_and_unknown_encoding);
    RUN(a_save_goes_as_its_shell);
    RUN(written_in_whole_pieces);
    RUN(a_gathered_part_fails_whole);
    RUN_CARD_WRITES();
)
