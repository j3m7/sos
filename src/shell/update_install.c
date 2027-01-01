// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `update install <file>` and `update back` (docs/design/ota.md §4, §6): the image checked and written
// into the idle slot, or the one that lies there put right again, a sector per step, and then started
// on trial. What is accepted and in which order it is written is decided in updimg.c, updrules.c,
// updback.c and updwrite.c; this gives them the file, the flash and the hash.

#include "shell/update_cmd.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/flashlayout.h"
#include "core/flashslot.h"
#include "core/heaptag.h"
#include "core/k256.h"
#include "core/log.h"
#include "core/restart.h"
#include "core/slot.h"
#include "core/updback.h"
#include "core/updrules.h"
#include "core/updrun.h"
#include "core/updtrust.h"
#include "core/updwrite.h"
#include "cron/cron.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/sha256hw.h"
#include "fs/fs.h"
#include "native/codecopy.h"
#include "shell/progline.h"

#define RECORD_MARK "SOS-UPDATE="
#define PATH_LEN    256         // a path of up to 255 bytes, and its NUL

typedef struct {
    updwrite_t w;
    updrules_find_t record, version;
    updrules_key_t key;
    updrules_kind_t kind;
    bool no_memory;                     // the signature couldn't be checked
    bool open;                          // `f` and `hold` are held
    bool asked;                         // written, and the restart asked for
    bool back;                          // `update back`: `kept` is the file, and there is no `f`
    updback_t kept;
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

static bool read_kept(void *ctx, uint32_t at, uint8_t *buf, uint32_t len) {
    const job_t *j = ctx;
    updback_read(&j->kept, at, buf, len);
    return true;
}

static bool keep_flagged(void *ctx, uint32_t at, const uint8_t *buf, uint32_t len) {
    const job_t *j = ctx;
    (void)at;
    return j->kept.copy ||              // it is there already, and nowhere else
           (flashslot_write(FLASHOP_UPDATE, UPDRUN_FLAG_OFFSET, buf, len) &&
            !memcmp(flashlayout_ptr(UPDRUN_FLAG_OFFSET), buf, len));
}

static bool write_flash(void *ctx, uint32_t at, const uint8_t *buf, uint32_t len) {
    const job_t *j = ctx;
    // Whatever this is asked for, nothing outside the idle slot.
    if (j->to == slot_running() || at % UPDWRITE_SECTOR || at > SLOT_SIZE - UPDWRITE_SECTOR)
        return false;
    // The slot's image goes, and with it the use of what was kept of it.
    if (!j->back && !at && !buf && !updrun_forget_kept())
        return false;
    return flashslot_write(FLASHOP_UPDATE, offset_of(j) + at, buf, len);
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
    j->key = updtrust_key(img);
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
static const updwrite_ops_t back_ops = {
    .file = read_kept, .write = write_flash, .flash = read_flash, .hash_start = hash_start,
    .hash_add = hash_add, .hash_end = hash_end, .key = key, .scan = scan, .kind = kind,
    .signature = signature, .keep = keep_flagged,
};

// --- the job ------------------------------------------------------------------------------------

static const char *why(const job_t *j, updwrite_result_t r) {
    switch (r) {
    case UPDWRITE_NOT_IMAGE:
        return j->w.why == UPDIMG_SIZE ? "not an image: its size is wrong"
             : j->w.why == UPDIMG_ON_TRIAL ? "a copy of a slot, not a build's sos.bin"
             : j->w.why == UPDIMG_SHAPE ? "an image, but not one of SOS's builds" : "not an image";
    case UPDWRITE_KEY:
        return updrules_key_text(j->key);
    case UPDWRITE_KIND:
        return updrules_kind_text(j->kind);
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

static void put_away(job_t *j) {
    hash_drop(j);
    if (j->open) {
        fs_close(&j->f);
        files_release(j->hold);
    }
    j->open = false;
}

static bool job_end(job_t *j) {
    put_away(j);
    heap_release(HEAP_FILES, j);
    installing = false;
    codecopy_rest(false);
    return false;
}

static bool failed(shell_t *sh, job_t *j, const char *text) {
    progline_clear(&j->line, sh);
    shell_eprintf(sh, "update: %s: %s\n", j->name, text);
    if (j->w.erased)
        shell_eprintf(sh, j->back ? "slot %c can't start now, but 'update back' can be tried again; "
                                    "the running firmware is as it was\n"
                                  : "slot %c is empty now; the running firmware is as it was\n",
                      j->to == SLOT_B ? 'B' : 'A');
    shell_job_failed(sh);
    return job_end(j);
}

static bool is_blank(const uint8_t *p, size_t len) {
    while (len && *p == 0xff)
        p++, len--;
    return !len;
}

static void start_finds(job_t *j) {
    updrules_find_start(&j->record, RECORD_MARK);
    updrules_find_start(&j->version, "SOS-VERSION=");
}

// The image in the slot with what was kept of it; with `copy`, the copy of the sector that an
// `update back` cut short may have left broken. False: there is none.
static bool start_back(job_t *j, bool copy) {
    const uint8_t *flagged = flashlayout_ptr(UPDRUN_FLAG_OFFSET);
    uint32_t size = copy && is_blank(flagged, UPDWRITE_SECTOR) ? 0
                    : updback_open(&j->kept, slot_bytes(j->to), flashlayout_ptr(UPDRUN_FIRST_OFFSET),
                                   flagged, SLOT_SIZE, copy);
    if (!size)
        return false;
    hash_drop(j);
    start_finds(j);
    updwrite_start_back(&j->w, &back_ops, j, size, SLOT_SIZE);
    return true;
}

// What restart_now() starts: the job may have ended by then.
static slot_id_t start_slot;
static char start_version[sizeof(((job_t *)0)->version.text)];

static void restart_now(void) {
    updrun_start(start_slot, start_version);
}

static void give_up_now(void) {
    updrun_give_up("asked for with 'update back'");
}

// The slot holds the image, checked: into it, once the SSH sessions are closed (core/restart.h).
static bool start_it(shell_t *sh, job_t *j) {
    start_slot = j->to;
    snprintf(start_version, sizeof(start_version), "%s",
             j->version.found ? j->version.text : "(no version)");
    progline_clear(&j->line, sh);
    if (j->key == UPDRULES_KEY_NONE)
        shell_printf(sh, "nothing vouches for this image: the running firmware isn't signed\n");
    shell_printf(sh, "slot %c: SOS %s, checked%s\n", j->to == SLOT_B ? 'B' : 'A', start_version,
                 j->back ? "" : " and written");
    shell_printf(sh, "restarting into it, on trial: it keeps itself after a minute if it is well, "
                     "and otherwise\nthis firmware comes back ('update' shows which one runs)\n");
    put_away(j);
    j->asked = true;
    restart_request(restart_now);
    return true;
}

static bool wait_restart(shell_t *sh, job_t *j, bool cancel) {
    if (!cancel && restart_pending()) {
        shell_job_wait_until(sh, shell_now_us() + 100000u);
        return true;
    }
    job_end(j);
    if (cancel)                         // too late to stop it
        return false;
    shell_eprintf(sh, "update: couldn't restart into it (see dmesg); the running firmware is as "
                      "it was\n");
    shell_job_failed(sh);
    return false;
}

static bool install_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (j->asked)
        return wait_restart(sh, j, cancel);
    if (cancel)
        return failed(sh, j, "stopped");
    if (!j->back && files_card_changed(j->hold))
        return failed(sh, j, FILES_CARD_CHANGED);
    updwrite_result_t r = updwrite_step(&j->w);
    if (r == UPDWRITE_DONE)
        return start_it(sh, j);
    if (j->back && r != UPDWRITE_MORE && !j->w.erased && !j->kept.copy && start_back(j, true))
        r = UPDWRITE_MORE;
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

static bool refused(shell_t *sh, const char *no) {
    if (!no)
        return false;
    shell_eprintf(sh, "update: %s\n", no);
    shell_job_failed(sh);
    return true;
}

// What both commands ask first. Both end with a restart, so cron's rule for `reboot` holds.
static const char *not_now(shell_t *sh) {
    slot_id_t at = slot_running();
    unsigned up_s;
    return at != SLOT_A && at != SLOT_B ? "this firmware doesn't run from an update slot"
         : updrun_on_trial() ? "the running firmware is on trial: 'update keep' or 'update back' first"
         : installing ? "another update is being installed"
         : codecopy_area() && codearea_emptying(codecopy_area()) ? "the copies of programs in flash are being erased: wait for that"
         : cron_reboot_refused(sh, &up_s) ? "a scheduled task can't restart the board this soon "
                                            "after its start" : NULL;
}

static void run(shell_t *sh, job_t *j) {
    installing = true;
    codecopy_rest(true);
    progline_start(&j->line, sh, true);
    shell_run_job(sh, install_step, j);
}

void update_back(shell_t *sh) {
    static const char name[] = "the older firmware";
    if (refused(sh, updrun_no_restart()))
        return;
    if (updrun_on_trial()) {
        shell_printf(sh, "restarting into the firmware from before\n");
        restart_request(give_up_now);
        shell_wait_restart(sh);
        return;
    }
    if (refused(sh, not_now(sh)))
        return;
    job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + sizeof(name));
    if (refused(sh, j ? NULL : "out of memory"))
        return;
    memcpy(j->name, name, sizeof(name));
    j->back = true;
    j->to = slot_running() == SLOT_A ? SLOT_B : SLOT_A;
    if (!start_back(j, false) && !start_back(j, true)) {
        heap_release(HEAP_FILES, j);
        refused(sh, "there is no older firmware to go back to");
        return;
    }
    shell_printf(sh, "the older firmware may not read settings saved since the update: if it can't, "
                     "the board is back here after %u minutes\n",
                 (unsigned)(UPDTRIAL_DEADLINE_MS / 60000u));
    run(sh, j);
}

void update_install(shell_t *sh, const char *name) {
    char path[PATH_LEN];
    const char *no = not_now(sh);
    if (!no && !path_resolve(sh->cwd, name, path, sizeof(path)))
        no = "path too long";
    if (refused(sh, no))
        return;
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    // SRAM: flash is programmed from it, and can't be from the PSRAM.
    size_t len = strlen(name) + 1;
    job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + len);
    fs_err_t err = j ? asdir_check(files_cred(sh), sh->cwd, name, path) : FS_OK;
    if (j && err == FS_OK)
        err = fs_open(&j->f, files_cred(sh), path, FS_O_READ);
    if (!j || err != FS_OK) {
        shell_eprintf(sh, "update: %s: %s\n", name, j ? fs_strerror(err) : "out of memory");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    memcpy(j->name, name, len);
    j->to = slot_running() == SLOT_A ? SLOT_B : SLOT_A;
    start_finds(j);
    uint64_t size = fs_size(&j->f);
    updwrite_start(&j->w, &ops, j, size > SLOT_SIZE ? UINT32_MAX : (uint32_t)size, SLOT_SIZE);
    j->hold = files_hold();
    j->open = true;
    run(sh, j);
}
