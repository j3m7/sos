// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `update install <file>` (docs/design/ota.md §4): the image checked and written into the idle slot,
// a sector per step. What is accepted and in which order it is written is decided in updimg.c,
// updrules.c and updwrite.c; this gives them the file, the flash and the hash.

#include "shell/update_cmd.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/flashslot.h"
#include "core/heaptag.h"
#include "core/k256.h"
#include "core/otpread.h"
#include "core/slot.h"
#include "core/updrules.h"
#include "core/updwrite.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/sha256hw.h"
#include "fs/fs.h"
#include "shell/progline.h"

#define RECORD_MARK "SOS-UPDATE="
#define PATH_LEN    256         // a path of up to 255 bytes, and its NUL

typedef struct {
    updwrite_t w;
    updrules_find_t record, version;
    updrules_key_t key;
    updrules_kind_t kind;
    bool no_memory;                     // the signature couldn't be checked
    fs_file_t f;
    fs_err_t err;                       // of the last read that failed
    slot_id_t to;
    files_hold_t hold;
    bool hashing, hw;                   // a hash is open; on the SHA-256 block, not `sha`
    wc_Sha256 sha;
    progline_t line;
    char name[];
} job_t;

static bool installing;                 // one at a time: there is one idle slot

static uint32_t offset_of(const job_t *j) {
    return j->to == SLOT_B ? SLOT_B_OFFSET : SLOT_A_OFFSET;
}

// --- what updwrite.c asks for -------------------------------------------------------------------

static bool read_file(void *ctx, uint32_t at, uint8_t *buf, uint32_t len) {
    job_t *j = ctx;
    size_t got = 0;
    j->err = fs_tell(&j->f) == at ? FS_OK : fs_seek(&j->f, at);
    if (j->err == FS_OK)
        j->err = fs_read(&j->f, buf, len, &got);
    return j->err == FS_OK && got == len;
}

static bool write_flash(void *ctx, uint32_t at, const uint8_t *buf, uint32_t len) {
    const job_t *j = ctx;
    // Whatever this is asked for, nothing outside the idle slot.
    if (j->to == slot_running() || at % UPDWRITE_SECTOR || at > SLOT_SIZE - UPDWRITE_SECTOR)
        return false;
    return flashslot_write(offset_of(j) + at, buf, len);
}

static void read_flash(void *ctx, uint32_t at, uint8_t *buf, uint32_t len) {
    const job_t *j = ctx;
    memcpy(buf, slot_bytes(j->to) + at, len);
}

static void hash_drop(job_t *j) {
    if (j->hashing && j->hw)
        sha256hw_abort();
    else if (j->hashing)
        wc_Sha256Free(&j->sha);
    j->hashing = false;
}

static bool hash_start(void *ctx) {
    job_t *j = ctx;
    hash_drop(j);
    j->hw = sha256hw_begin();
    j->hashing = j->hw || wc_InitSha256(&j->sha) == 0;
    return j->hashing;
}

static bool hash_add(void *ctx, const uint8_t *buf, uint32_t len) {
    job_t *j = ctx;
    if (!j->hw)
        return wc_Sha256Update(&j->sha, buf, len) == 0;
    sha256hw_update(buf, len);
    return true;
}

static bool hash_end(void *ctx, uint8_t hash[32]) {
    job_t *j = ctx;
    bool ok = true;
    if (j->hw) {
        sha256hw_finish(hash);
        j->hashing = false;
    } else {
        ok = wc_Sha256Final(&j->sha, hash) == 0;
        hash_drop(j);
    }
    return ok;
}

static bool key(void *ctx, const updimg_t *img) {
    job_t *j = ctx;
    otpread_status_t st;
    bootkey_otp_t otp;
    uint8_t hash[BOOTKEY_HASH_LEN];
    size_t len;
    const uint8_t *own = NULL, *image = slot_running_image(XIP_BASE, &len);
    bootkey_image_t running = bootkey_image_pubkey(image, len, &own);
    otpread_status(&st);
    bool keys = otpread_bootkeys(&otp) &&
                wc_Sha256Hash(img->pubkey, sizeof(img->pubkey), hash) == 0;
    j->key = updrules_key(img, st.secure_boot, keys ? &otp : NULL, hash, running, own);
    return j->key == UPDRULES_KEY_OK || j->key == UPDRULES_KEY_NONE;
}

static void scan(void *ctx, const uint8_t *buf, uint32_t len) {
    job_t *j = ctx;
    updrules_find(&j->record, buf, len);
    updrules_find(&j->version, buf, len);
}

static bool kind(void *ctx) {
    job_t *j = ctx;
    j->kind = updrules_kind(slot_update_record() + sizeof(RECORD_MARK) - 1, &j->record);
    return j->kind == UPDRULES_KIND_OK;
}

static bool signature(void *ctx, const updimg_t *img) {
    job_t *j = ctx;
    k256_result_t r = k256_verify(img->pubkey, img->sig, img->hash);
    j->no_memory = r == K256_FAILED;
    return r == K256_GOOD;
}

static const updwrite_ops_t ops = {
    .file = read_file, .write = write_flash, .flash = read_flash, .hash_start = hash_start,
    .hash_add = hash_add, .hash_end = hash_end, .key = key, .scan = scan, .kind = kind,
    .signature = signature,
};

// --- the job ------------------------------------------------------------------------------------

static const char *why(const job_t *j, updwrite_result_t r) {
    switch (r) {
    case UPDWRITE_NOT_IMAGE:
        return j->w.why == UPDIMG_SIZE ? "not an image: its size is wrong"
             : j->w.why == UPDIMG_ON_TRIAL ? "a copy of a slot, not a build's sos.bin"
             : j->w.why == UPDIMG_SHAPE ? "an image, but not one of SOS's builds" : "not an image";
    case UPDWRITE_KEY:
        return j->key == UPDRULES_KEY_UNSIGNED ? "it isn't signed, and this board's firmware is"
             : j->key == UPDRULES_KEY_OTHER ? "it is signed with a key this board doesn't accept"
                                            : "can't tell which key this board accepts";
    case UPDWRITE_KIND:
        return j->kind == UPDRULES_KIND_OTHER ? "it is for another board or carrier"
                                              : "it is too old to be installed this way: use USB";
    case UPDWRITE_HASH:
        return "damaged: its hash is wrong";
    case UPDWRITE_SIGNATURE:
        return j->no_memory ? "out of memory for checking its signature" : "its signature is wrong";
    case UPDWRITE_FILE:
        return j->err == FS_OK ? "the file is shorter than it was" : fs_strerror(j->err);
    case UPDWRITE_CHANGED:
        return "what was written isn't what was checked";
    default:
        return "flash couldn't be written";
    }
}

static bool job_end(job_t *j) {
    hash_drop(j);
    fs_close(&j->f);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    installing = false;
    return false;
}

static bool failed(shell_t *sh, job_t *j, const char *text) {
    progline_clear(&j->line, sh);
    shell_eprintf(sh, "update: %s: %s\n", j->name, text);
    if (j->w.erased)
        shell_eprintf(sh, "slot %c is empty now; the running firmware is as it was\n",
                      j->to == SLOT_B ? 'B' : 'A');
    shell_job_failed(sh);
    return job_end(j);
}

static bool install_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel)
        return failed(sh, j, "stopped");
    if (files_card_changed(j->hold))
        return failed(sh, j, FILES_CARD_CHANGED);
    updwrite_result_t r = updwrite_step(&j->w);
    if (r == UPDWRITE_DONE) {
        progline_clear(&j->line, sh);
        if (j->key == UPDRULES_KEY_NONE)
            shell_printf(sh, "nothing vouches for this image: the running firmware isn't signed\n");
        shell_printf(sh, "slot %c: SOS %s, checked and written\n", j->to == SLOT_B ? 'B' : 'A',
                     j->version.found ? j->version.text : "(no version)");
        return job_end(j);
    }
    if (r != UPDWRITE_MORE)
        return failed(sh, j, why(j, r));
    if (progline_due(&j->line, sh)) {
        char text[48];
        snprintf(text, sizeof(text), "%s %u%%", j->w.erased ? "writing" : "checking",
                 (unsigned)((uint64_t)updwrite_done(&j->w) * 100 / updwrite_total(&j->w)));
        progline_draw(&j->line, sh, text, NULL);
    }
    shell_job_ready(sh);
    return true;
}

void update_install(shell_t *sh, const char *name) {
    char path[PATH_LEN];
    slot_id_t at = slot_running();
    const char *no = at != SLOT_A && at != SLOT_B ? "this firmware doesn't run from an update slot"
                   : installing ? "another update is being installed"
                   : !path_resolve(sh->cwd, name, path, sizeof(path)) ? "path too long" : NULL;
    if (no) {
        shell_eprintf(sh, "update: %s\n", no);
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    // SRAM: flash is programmed from it, and can't be from the PSRAM.
    size_t len = strlen(name) + 1;
    job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + len);
    fs_err_t err = j ? fs_open(&j->f, files_cred(sh), path, FS_O_READ) : FS_OK;
    if (!j || err != FS_OK) {
        shell_eprintf(sh, "update: %s: %s\n", name, j ? fs_strerror(err) : "out of memory");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    memcpy(j->name, name, len);
    j->to = at == SLOT_A ? SLOT_B : SLOT_A;
    updrules_find_start(&j->record, RECORD_MARK);
    updrules_find_start(&j->version, "SOS-VERSION=");
    uint64_t size = fs_size(&j->f);
    updwrite_start(&j->w, &ops, j, size > SLOT_SIZE ? UINT32_MAX : (uint32_t)size, SLOT_SIZE);
    j->hold = files_hold();
    installing = true;
    progline_start(&j->line, sh, true);
    shell_run_job(sh, install_step, j);
}
