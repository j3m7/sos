// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `verify <image> [<key.pem>]` (docs/design/signing.md §7): is a sos.bin whole, who signed it, and
// would `update install` take it? A job: the file is read in short steps, and each of the two long
// calls, a private key's public half and the signature, is a step of its own.

#include "files/verify.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/k256.h"
#include "core/loopwake.h"
#include "core/slot.h"
#include "core/updtrust.h"
#include "files/files.h"
#include "files/imgread.h"
#include "files/keyload.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "shell/progline.h"

#define PATH_LEN 256            // a path of up to 255 bytes, and its NUL
#define STEP_US  20000          // reading per job step
#define OUT_ROOM 700            // the longest answer

typedef struct {
    enum { KEY, READ, SIGNATURE, SAY } state;
    keyload_t *key;                     // NULL: none was given, or `pub` has it by now
    bool has_key;
    uint8_t pub[64];
    fs_file_t f;
    files_hold_t hold;
    imgread_result_t read;
    k256_result_t sig;
    progline_t line;
    imgread_t r;
    const char *key_name;               // after the image's in names[]
    char names[];
} verify_job_t;

static bool end(shell_t *sh, verify_job_t *j, bool ok) {
    progline_clear(&j->line, sh);
    if (!ok)
        shell_job_failed(sh);
    imgread_stop(&j->r);
    keyload_free(j->key);
    fs_close(&j->f);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool failed(shell_t *sh, verify_job_t *j, const char *name, const char *why) {
    progline_clear(&j->line, sh);
    files_say(sh, 1, "verify: ", name, ": ", why, NULL);
    return end(sh, j, false);
}

// The signature's lines. False: not one to rely on.
static bool say_signature(shell_t *sh, const verify_job_t *j) {
    const updimg_t *img = &j->r.img;
    if (!img->is_signed) {
        shell_printf(sh, "signature:  none: nothing vouches for this image\n");
        return !j->has_key;
    }
    shell_printf(sh, "signature:  %s\n", j->sig == K256_GOOD ? "verified" : "incorrect");
    if (j->sig != K256_GOOD)
        return false;
    uint8_t hash[BOOTKEY_HASH_LEN];
    updtrust_t t;
    char text[UPDTRUST_TEXT], hex[UPDTRUST_HEX];
    if (!updtrust_whose(img->pubkey, hash, &t))
        return false;
    updtrust_hex(hash, hex);
    updtrust_text(&t, text);
    shell_printf(sh, "key:        %s\n            %s\n", hex, text);
    if (t.dev)
        shell_printf(sh, "            WARNING: a PUBLIC development key: anyone can sign with it\n");
    if (!j->has_key)
        return true;
    bool same = !memcmp(j->pub, img->pubkey, sizeof(j->pub));
    files_say(sh, 0, same ? "            the key in " : "            NOT the key in ", j->key_name, NULL);
    return same;
}

static void say_update(shell_t *sh, const verify_job_t *j, bool ok) {
#ifdef SOS_UPDATE_INSTALL
    updrules_key_t key = updtrust_key(&j->r.img);
    updrules_kind_t kind = updrules_kind(slot_update_record() + sizeof("SOS-UPDATE=") - 1, &j->r.record);
    const char *no = key != UPDRULES_KEY_OK && key != UPDRULES_KEY_NONE ? updrules_key_text(key)
                   : kind != UPDRULES_KIND_OK ? updrules_kind_text(kind)
                   : !ok ? "it isn't as it was made" : NULL;
    shell_printf(sh, "this board: 'update install' would %s%s\n", no ? "refuse it: " : "take it", no ? no : "");
#else
    (void)sh, (void)j, (void)ok;
#endif
}

static bool say(shell_t *sh, verify_job_t *j) {
    const imgread_t *r = &j->r;
    bool whole = j->read == IMGREAD_OK;
    progline_clear(&j->line, sh);
    shell_printf(sh, "SOS %s, for %s\n", r->version.found ? r->version.text : "(no version)", imgread_board(r));
    shell_printf(sh, "hash:       %s\n", whole ? "verified" : "incorrect: the file is damaged");
    // What was signed is the hash: with a wrong one there is nothing to say about who signed it.
    bool ok = whole && say_signature(sh, j);
    say_update(sh, j, whole && (!r->img.is_signed || j->sig == K256_GOOD));
    return end(sh, j, ok);
}

static bool verify_step(shell_t *sh, void *arg, bool cancel) {
    verify_job_t *j = arg;
    if (cancel) {
        progline_clear(&j->line, sh);
        shell_eprintf(sh, "verify: stopped\n");
        return end(sh, j, false);
    }
    if (files_card_changed(j->hold))
        return failed(sh, j, j->names, FILES_CARD_CHANGED);
    if (j->state == SAY)
        return shell_job_room(sh, OUT_ROOM) ? say(sh, j) : true;
    if (j->state == KEY) {
        const char *why = j->key ? keyload_check(j->key) : NULL;
        if (why)
            return failed(sh, j, j->key_name, why);
        if (j->key)
            memcpy(j->pub, j->key->key.pub, sizeof(j->pub));
        keyload_free(j->key);
        j->key = NULL;
        j->state = READ;
    } else if (j->state == READ) {
        uint64_t t0 = time_us_64();
        for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++)
            if ((j->read = imgread_step(&j->r)) != IMGREAD_MORE)
                break;
        if (j->read == IMGREAD_REFUSED)
            return failed(sh, j, j->names, imgread_why(&j->r));
        if (j->read != IMGREAD_MORE)
            j->state = j->read == IMGREAD_OK && j->r.img.is_signed ? SIGNATURE : SAY;
        if (progline_due(&j->line, sh)) {
            char text[24];
            snprintf(text, sizeof(text), "checking %u%%", imgread_percent(&j->r));
            progline_draw(&j->line, sh, text, NULL);
        }
    } else {
        j->sig = k256_verify(j->r.img.pubkey, j->r.img.sig, j->r.img.hash);
        if (j->sig == K256_FAILED)
            return failed(sh, j, j->names, "out of memory for checking its signature");
        j->state = SAY;
    }
    shell_job_ready(sh);
    return true;
}

static void refused(shell_t *sh, const char *name, const char *why) {
    files_say(sh, 1, "verify: ", name, ": ", why, NULL);
    shell_job_failed(sh);
}

static void cmd_verify(shell_t *sh, int argc, char **argv) {
    if (argc < 2 || argc > 3 || argv[1][0] == '-') {
        shell_eprintf(sh, "usage: verify <image> [<key.pem>]\n");
        shell_job_misused(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    const char *image = argv[1], *key = argc == 3 ? argv[2] : NULL, *why = NULL;
    size_t n = strlen(image) + 1, k = key ? strlen(key) + 1 : 0;
    char path[PATH_LEN];
    verify_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + n + k);
    if (!j) {
        refused(sh, image, "out of memory");
        return;
    }
    memcpy(j->names, image, n);
    if (key) {
        j->key_name = memcpy(j->names + n, key, k);
        j->has_key = true;
        j->key = path_resolve(sh->cwd, key, path, sizeof(path)) ? keyload_open(files_cred(sh), path, &why) : NULL;
        fs_err_t walk = j->key ? asdir_check(files_cred(sh), sh->cwd, key, path) : FS_OK;
        if (walk != FS_OK) {
            why = fs_strerror(walk);
            keyload_free(j->key);
            j->key = NULL;
        }
        if (!j->key) {
            refused(sh, key, why ? why : "path too long");
            heap_release(HEAP_FILES, j);
            return;
        }
        if (j->key->shared)
            files_say(sh, 1, "verify: warning: others can read the private key in ", key, " (chmod 600)", NULL);
    }
    if (!path_resolve(sh->cwd, image, path, sizeof(path))) {
        why = "path too long";
    } else {
        fs_err_t err = asdir_check(files_cred(sh), sh->cwd, image, path);
        if (err == FS_OK)
            err = fs_open(&j->f, files_cred(sh), path, FS_O_READ);
        why = err == FS_OK ? NULL : fs_strerror(err);
    }
    if (why) {
        refused(sh, image, why);
        keyload_free(j->key);
        heap_release(HEAP_FILES, j);
        return;
    }
    imgread_start(&j->r, &j->f);
    j->hold = files_hold();
    progline_start(&j->line, sh, true);
    shell_run_job(sh, verify_step, j);
}

const shell_cmd_t verify_commands[] = {
    {"verify", NULL, cmd_verify, NULL, SHELL_PATH | SHELL_GLOB},
    {0},
};
