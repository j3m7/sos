// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sign <in> <out> <key.pem>` (docs/design/signing.md §6): a signed copy of a sos.bin, as picotool would
// have signed it. A job: reading and copying go in short steps, and each of the long calls (the key's
// public half, the signature, and its two checks) is a step of its own.
//
// No signature is written or shown before k256.c, which shares no code with what made it, has found it
// right: a faulty one can give the key away. The copy is called <out>.part until it has been read back
// and checked as `verify` would.

#include "files/sign.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/health.h"
#include "core/heaptag.h"
#include "core/k1key.h"
#include "core/k256.h"
#include "core/loopwake.h"
#include "core/updboard.h"
#include "core/updtrust.h"
#include "files/files.h"
#include "files/imgread.h"
#include "files/keyload.h"
#include "files/partname.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "shell/progline.h"

#define PATH_LEN 256            // a path of up to 255 bytes, and its NUL
#define STEP_US  20000          // reading and copying per job step
#define OUT_ROOM 1000           // the longest answer

typedef struct {
    enum { READ, KEY, SAY_IN, COPY, SIGN, CHECK, WRITE, READ_BACK, CHECK_BACK, INSTALL } state;
    keyload_t *key;                     // until the signature is made
    uint8_t pub[64], hash[32], sig[64];
    char key_hex[UPDTRUST_HEX];
    updimg_signed_t block;
    uint32_t at;                        // copied so far
    wc_Sha256 sha;                      // of what was copied
    bool hashing;
    fs_file_t in, part;
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
    bool in_open, part_open;
    bool part_made;                     // <out>.part is ours, to remove
    uint64_t synced_at;
    files_hold_t hold;
    progline_t line;
    imgread_t r;                        // the input, and in the end what was written
    char version[sizeof(((updrules_find_t *)0)->text)];
    char out_path[PATH_LEN], part_path[PATH_LEN];
    const char *out_name, *key_name;    // after the input's in names[]
    char names[];
} sign_job_t;

static bool end(shell_t *sh, sign_job_t *j) {
    progline_clear(&j->line, sh);
    imgread_stop(&j->r);
    if (j->hashing)
        wc_Sha256Free(&j->sha);
    keyload_free(j->key);
    if (j->in_open)
        fs_close(&j->in);
    if (j->part_open)
        fs_close(&j->part);
    if (j->part_made && !files_card_changed(j->hold))   // on another card nothing is ours
        files_remove_made(sh, "sign", files_cred(sh), j->part_path, &j->part_id);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool failed(shell_t *sh, sign_job_t *j, const char *name, const char *why) {
    progline_clear(&j->line, sh);
    files_say(sh, 1, "sign: ", name, ": ", why, NULL);
    shell_job_failed(sh);
    return end(sh, j);
}

static bool go(shell_t *sh, sign_job_t *j, int state) {
    j->state = state;
    shell_job_ready(sh);
    return true;
}

static void progress(shell_t *sh, sign_job_t *j, const char *what, unsigned percent) {
    char text[24];
    if (!progline_due(&j->line, sh))
        return;
    snprintf(text, sizeof(text), "%s %u%%", what, percent);
    progline_draw(&j->line, sh, text, NULL);
}

// The input, or what was written, read through. False: the job has ended.
static bool read_through(shell_t *sh, sign_job_t *j, const char *name, int next) {
    imgread_result_t got = IMGREAD_MORE;
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; got == IMGREAD_MORE && loop_step_more(t0, time_us_64(), STEP_US, round); round++)
        got = imgread_step(&j->r);
    progress(sh, j, "checking", imgread_percent(&j->r));
    if (got == IMGREAD_REFUSED || got == IMGREAD_DAMAGED)
        return failed(sh, j, name, got == IMGREAD_DAMAGED ? "damaged: its hash is wrong" : imgread_why(&j->r));
    return go(sh, j, got == IMGREAD_OK ? next : (int)j->state);
}

static bool check_key(shell_t *sh, sign_job_t *j) {
    const char *why = keyload_check(j->key);
    if (why)
        return failed(sh, j, j->key_name, why);
    memcpy(j->pub, j->key->key.pub, sizeof(j->pub));
    return go(sh, j, SAY_IN);
}

// What is about to be signed, and with what.
static bool say_in(shell_t *sh, sign_job_t *j) {
    const imgread_t *r = &j->r;
    uint8_t hash[BOOTKEY_HASH_LEN];
    updtrust_t t;
    char theirs[UPDTRUST_HEX] = "";
    if (!shell_job_room(sh, OUT_ROOM))
        return true;
    if (r->img.is_signed && updtrust_whose(r->img.pubkey, hash, &t))
        updtrust_hex(hash, theirs);
    if (!updtrust_whose(j->pub, hash, &t))
        return failed(sh, j, j->key_name, "the hash failed");
    updtrust_hex(hash, j->key_hex);
    uint32_t limit = updboard_limit(r->record.found ? r->record.text : NULL);
    if (limit < r->size || limit - r->size < (r->img.is_signed ? 0 : UPDIMG_SIGN_ADDS))
        return failed(sh, j, j->names, "signed, it would be too large for its board");
    snprintf(j->version, sizeof(j->version), "%s", r->version.found ? r->version.text : "(no version)");
    progline_clear(&j->line, sh);
    files_say(sh, 0, j->names, ": SOS ", j->version, ", for ", imgread_board(r), theirs[0] ? "," : ", not signed", NULL);
    if (theirs[0])
        shell_printf(sh, "  signed with %s: that signature is replaced\n", theirs);
    if (!r->record.found)
        shell_eprintf(sh, "sign: WARNING: this image names no board: 'update install' won't take it\n");
    keyload_warn(sh, "sign", j->key_name, j->key, &t);
    fs_err_t err = files_open_new(&j->part, files_cred(sh), j->part_path, &j->part_id);
    if (err == FS_EXIST) {
        files_part_exists(sh, "sign", j->part_path);
        shell_job_failed(sh);
        return end(sh, j);
    }
    if (err != FS_OK)
        return failed(sh, j, j->part_path, fs_strerror(err));
    j->part_open = j->part_made = true;
    j->synced_at = time_us_64();
    j->hashing = wc_InitSha256(&j->sha) == 0;
    return j->hashing ? go(sh, j, COPY) : failed(sh, j, j->names, "the hash couldn't start");
}

// NULL, or why not.
static const char *read_at(sign_job_t *j, uint32_t len) {
    size_t got = 0;
    fs_err_t err = fs_tell(&j->in) == j->at ? FS_OK : fs_seek(&j->in, j->at);
    if (err == FS_OK)
        err = fs_read(&j->in, j->r.buf, len, &got);
    return err != FS_OK ? fs_strerror(err) : got != len ? "the file is shorter than it was" : NULL;
}

static fs_err_t write_part(sign_job_t *j, const uint8_t *buf, uint32_t len) {
    size_t put = 0;
    fs_err_t err = fs_write(&j->part, buf, len, &put);
    return err == FS_OK && put != len ? FS_NOSPC : err;
}

// The input's last block: hashed, so that all of it is what was checked, and then built anew. Both hashes
// are of the same bytes up to here.
static const char *new_block(sign_job_t *j) {
    uint32_t def = j->at, size = j->r.img.size - def, hashed = j->r.img.hashed - def;
    const char *why = read_at(j, size);
    if (why)
        return why;
    wc_Sha256 before;
    uint8_t was[32];
    if (wc_InitSha256(&before) != 0)
        return "the hash failed";
    bool ok = wc_Sha256Copy(&j->sha, &before) == 0 && wc_Sha256Update(&before, j->r.buf, hashed) == 0 &&
              wc_Sha256Final(&before, was) == 0;
    wc_Sha256Free(&before);
    if (!ok)
        return "the hash failed";
    if (memcmp(was, j->r.img.hash, sizeof(was)))
        return "the file changed meanwhile";
    updimg_sign_start(j->r.head, j->r.buf, &j->r.img, j->pub, &j->block);
    ok = wc_Sha256Update(&j->sha, j->block.block, j->block.hashed) == 0 && wc_Sha256Final(&j->sha, j->hash) == 0;
    wc_Sha256Free(&j->sha);
    j->hashing = false;
    return ok ? NULL : "the hash failed";
}

static bool copy(shell_t *sh, sign_job_t *j) {
    uint32_t def = j->r.img.flag_at - UPDIMG_FLAG_IN;
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; j->at < def && loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        uint32_t n = def - j->at < sizeof(j->r.buf) ? def - j->at : sizeof(j->r.buf);
        const char *why = read_at(j, n);
        if (why)
            return failed(sh, j, j->names, why);
        if (wc_Sha256Update(&j->sha, j->r.buf, n) != 0)
            return failed(sh, j, j->names, "the hash failed");
        fs_err_t err = write_part(j, j->r.buf, n);
        if (err == FS_OK)
            err = files_sync_if_due(&j->part, &j->synced_at);
        if (err != FS_OK)
            return failed(sh, j, j->part_path, fs_strerror(err));
        j->at += n;
    }
    progress(sh, j, "writing", (unsigned)((uint64_t)j->at * 100 / def));
    if (j->at < def)
        return go(sh, j, COPY);
    const char *why = new_block(j);
    return why ? failed(sh, j, j->names, why) : go(sh, j, SIGN);
}

static bool make_signature(shell_t *sh, sign_job_t *j) {
    const char *no = health_keys_ready(HEALTH_GATE_KEYS);
    if (no) {
        progline_clear(&j->line, sh);
        shell_eprintf(sh, "sign: health check %s failed: nothing is signed (see 'health')\n", no);
        shell_job_failed(sh);
        return end(sh, j);
    }
    k1key_result_t r = k1key_sign(j->key->key.priv, j->hash, j->sig);
    keyload_free(j->key);
    j->key = NULL;
    return r == K1KEY_OK ? go(sh, j, CHECK) : failed(sh, j, j->names, "the signature couldn't be made (memory?)");
}

static bool check_signature(shell_t *sh, sign_job_t *j) {
    k256_result_t r = k256_verify(j->pub, j->sig, j->hash);
    if (r == K256_GOOD)
        return go(sh, j, WRITE);
    memset(j->sig, 0, sizeof(j->sig));
    return failed(sh, j, j->names, r == K256_FAILED ? "out of memory for checking the signature"
                                                    : "the signature came out wrong, and was dropped: try again");
}

static bool write_block(shell_t *sh, sign_job_t *j) {
    updimg_sign_finish(&j->block, j->hash, j->sig);
    fs_err_t err = write_part(j, j->block.block, j->block.len);
    if (err == FS_OK)
        err = fs_sync(&j->part);
    fs_err_t closed = fs_close(&j->part);
    j->part_open = false;
    fs_close(&j->in);
    j->in_open = false;
    if (err == FS_OK)
        err = closed;
    if (err == FS_OK)
        err = fs_open(&j->in, files_cred(sh), j->part_path, FS_O_READ);
    if (err != FS_OK)
        return failed(sh, j, j->part_path, fs_strerror(err));
    j->in_open = true;
    fs_id_t id;                             // what is read back is the file written
    if (fs_file_id(&j->in, &id) != FS_OK || id.ino != j->part_id.ino || id.gen != j->part_id.gen)
        return failed(sh, j, j->part_path, "another file is in the temporary file's place");
    imgread_start(&j->r, &j->in);
    return go(sh, j, READ_BACK);
}

static bool check_back(shell_t *sh, sign_job_t *j) {
    const updimg_t *img = &j->r.img;
    k256_result_t r = img->is_signed && !memcmp(img->pubkey, j->pub, sizeof(j->pub)) &&
                      !memcmp(img->hash, j->hash, sizeof(j->hash))
                          ? k256_verify(img->pubkey, img->sig, img->hash) : K256_BAD;
    return r == K256_GOOD ? go(sh, j, INSTALL)
                          : failed(sh, j, j->part_path, r == K256_FAILED ? "out of memory for checking the signature"
                                                                         : "what was written isn't what was signed");
}

static bool install(shell_t *sh, sign_job_t *j) {
    const fs_cred_t *who = files_cred(sh);
    if (!shell_job_room(sh, OUT_ROOM))
        return true;
    fs_close(&j->in);
    j->in_open = false;
    if (files_not_made(who, j->part_path, &j->part_id)) {
        shell_job_failed(sh);
        return end(sh, j);                  // which says that it is left, or gone
    }
    fs_err_t err = fs_take_mode(who, j->part_path, j->out_path, FS_MODE_FILE);
    if (err == FS_OK)
        err = fs_rename(who, j->part_path, j->out_path, 0);
    if (err != FS_OK)
        return failed(sh, j, j->out_name, err == FS_EXIST ? "exists; not replaced" : fs_strerror(err));
    j->part_made = false;
    progline_clear(&j->line, sh);
    files_say(sh, 0, j->out_name, ": signed with ", j->key_hex, ", and checked", NULL);
    char image[UPDTRUST_HEX];
    updtrust_hex(j->hash, image);
    // The hashes first, a line each: a long line's end gives way to who did it (shell/record.h).
    shell_log_change(sh, "sign: image %s, SOS %s", image, j->version);
    shell_log_change(sh, "sign: key %s", j->key_hex);
    return end(sh, j);
}

static bool sign_step(shell_t *sh, void *arg, bool cancel) {
    sign_job_t *j = arg;
    if (cancel) {
        progline_clear(&j->line, sh);
        shell_eprintf(sh, "sign: stopped\n");
        shell_job_failed(sh);
        return end(sh, j);
    }
    if (files_card_changed(j->hold))
        return failed(sh, j, j->names, FILES_CARD_CHANGED);
    switch (j->state) {
    case READ:       return read_through(sh, j, j->names, KEY);
    case KEY:        return check_key(sh, j);
    case SAY_IN:     return say_in(sh, j);
    case COPY:       return copy(sh, j);
    case SIGN:       return make_signature(sh, j);
    case CHECK:      return check_signature(sh, j);
    case WRITE:      return write_block(sh, j);
    case READ_BACK:  return read_through(sh, j, j->part_path, CHECK_BACK);
    case CHECK_BACK: return check_back(sh, j);
    case INSTALL:    return install(sh, j);
    }
    return failed(sh, j, j->names, "?");
}

static bool refused(shell_t *sh, const char *name, const char *why) {
    files_say(sh, 1, "sign: ", name, ": ", why, NULL);
    shell_job_failed(sh);
    return false;
}

// Everything that can be refused at once. False: said why.
static bool prepare(shell_t *sh, sign_job_t *j) {
    char path[PATH_LEN];
    const char *why = NULL;
    fs_stat_t st;
    if (!path_resolve(sh->cwd, j->out_name, j->out_path, sizeof(j->out_path)) ||
        !part_name(j->part_path, sizeof(j->part_path), j->out_path))
        return refused(sh, j->out_name, "path too long");
    fs_err_t walk = asdir_dots(files_cred(sh), sh->cwd, j->out_name);
    if (walk != FS_OK)
        return refused(sh, j->out_name, fs_strerror(walk));
    if (fs_stat(files_cred(sh), j->out_path, &st) == FS_OK)
        return refused(sh, j->out_name, "exists; not replaced");
    if (path_names_dir(j->out_name))
        return refused(sh, j->out_name, fs_strerror(FS_ISDIR));
    j->key = path_resolve(sh->cwd, j->key_name, path, sizeof(path)) ? keyload_open(files_cred(sh), path, &why) : NULL;
    if (!j->key)
        return refused(sh, j->key_name, why ? why : "path too long");
    fs_err_t err = asdir_check(files_cred(sh), sh->cwd, j->key_name, path);
    if (err != FS_OK)
        return refused(sh, j->key_name, fs_strerror(err));
    if (!j->key->key.has_private)
        return refused(sh, j->key_name, "only a public half: signing takes the private key");
    if (j->key->shared)
        return refused(sh, j->key_name, "others can read this private key: 'chmod 600' it first");
    if (!path_resolve(sh->cwd, j->names, path, sizeof(path)))
        return refused(sh, j->names, "path too long");
    err = asdir_check(files_cred(sh), sh->cwd, j->names, path);
    if (err == FS_OK)
        err = fs_open(&j->in, files_cred(sh), path, FS_O_READ);
    if (err != FS_OK)
        return refused(sh, j->names, fs_strerror(err));
    j->in_open = true;
    return true;
}

static void cmd_sign(shell_t *sh, int argc, char **argv) {
    if (argc != 4 || argv[1][0] == '-') {
        shell_eprintf(sh, "usage: sign <in> <out> <key.pem>\n");
        shell_job_misused(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    size_t in = strlen(argv[1]) + 1, out = strlen(argv[2]) + 1, key = strlen(argv[3]) + 1;
    sign_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + in + out + key);
    if (!j) {
        refused(sh, argv[1], "out of memory");
        return;
    }
    memcpy(j->names, argv[1], in);
    j->out_name = memcpy(j->names + in, argv[2], out);
    j->key_name = memcpy(j->names + in + out, argv[3], key);
    if (!prepare(sh, j)) {
        keyload_free(j->key);
        heap_release(HEAP_FILES, j);
        return;
    }
    imgread_start(&j->r, &j->in);
    j->hold = files_hold();
    progline_start(&j->line, sh, true);
    shell_run_job(sh, sign_step, j);
}

const shell_cmd_t sign_commands[] = {
    {"sign", NULL, cmd_sign, NULL, SHELL_PATH},
    {0},
};
