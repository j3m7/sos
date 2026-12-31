// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `signkey` (docs/design/signing.md §3, §5): a firmware signing key made here, a key's hash, and its
// public half. A job, as making a key and working out a public half are each a long call. A new key is
// read back from the card, and its public half made again, before it is called made.

#include "files/signkey.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/health.h"
#include "core/heaptag.h"
#include "core/k1key.h"
#include "core/updtrust.h"
#include "files/files.h"
#include "files/keyload.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"

#define PATH_LEN 256            // a path of up to 255 bytes, and its NUL
#define OUT_ROOM 700            // the longest answer

typedef struct {
    enum { MAKE, READ, SAY } state;
    enum { HASH, NEW, PUBLIC } what;
    bool made;                          // the file at `path` is ours, and not yet known to be good
    keyload_t *key;
    files_hold_t hold;
    char path[PATH_LEN];
    char name[];                        // as typed
} signkey_job_t;

static bool end(shell_t *sh, signkey_job_t *j, const char *why) {
    if (j->made && !files_card_changed(j->hold))        // on another card nothing is ours
        fs_remove(files_cred(sh), j->path);
    if (why) {
        files_say(sh, 1, "signkey: ", j->name, ": ", why, NULL);
        shell_job_failed(sh);
    }
    keyload_free(j->key);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// NULL, or why there is no new key. What was written is removed by end().
static const char *write_new(shell_t *sh, signkey_job_t *j) {
    struct {
        uint8_t priv[K1KEY_PRIVATE], pub[K1KEY_PUBLIC];
        char pem[KEYFILE_PRIVATE_LEN];
    } *k = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*k));
    if (!k)
        return "out of memory";
    const char *why = k1key_make(k->priv, k->pub) == K1KEY_OK ? NULL : "the key couldn't be made (memory?)";
    if (!why) {
        fs_file_t f;
        size_t len = keyfile_write_private(k->priv, k->pub, k->pem), put = 0;
        fs_err_t err = fs_open(&f, files_cred(sh), j->path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
        if (err == FS_OK) {
            j->made = true;
            err = fs_write(&f, k->pem, len, &put);
            if (err == FS_OK && put != len)
                err = FS_NOSPC;
            if (err == FS_OK)
                err = fs_sync(&f);
            fs_err_t closed = fs_close(&f);
            err = err == FS_OK ? closed : err;
        }
        why = err == FS_OK ? NULL : err == FS_EXIST ? "exists; not replaced" : fs_strerror(err);
    }
    wc_ForceZero(k, sizeof(*k));
    heap_release(HEAP_FILES, k);
    return why;
}

static const char *read_key(shell_t *sh, signkey_job_t *j) {
    const char *why = NULL;
    fs_err_t err = asdir_check(files_cred(sh), sh->cwd, j->name, j->path);
    if (err != FS_OK)
        return fs_strerror(err);
    j->key = keyload_open(files_cred(sh), j->path, &why);
    return j->key ? keyload_check(j->key) : why;
}

static bool say(shell_t *sh, signkey_job_t *j) {
    uint8_t hash[BOOTKEY_HASH_LEN];
    char hex[UPDTRUST_HEX];
    updtrust_t t;
    if (!updtrust_whose(j->key->key.pub, hash, &t))
        return end(sh, j, "the hash failed");
    updtrust_hex(hash, hex);
    if (j->what == NEW) {
        sdcard_health_t card;
        sdcard_health_state(&card);
        files_say(sh, 0, j->name, ": a new signing key, readable by you alone", NULL);
        shell_printf(sh, "  key hash   %s\n", hex);
        shell_printf(sh, "Back it up: a board that trusts only this key takes no other firmware.\n");
        if (!card.encrypted)
            shell_eprintf(sh, "WARNING: this card isn't encrypted: whoever has the card has the key\n");
        shell_log_change(sh, "signkey: made %s", hex);
        j->made = false;                // it stays
    } else if (j->what == PUBLIC) {
        char pem[KEYFILE_PUBLIC_LEN];
        shell_write(sh, pem, keyfile_write_public(j->key->key.pub, pem));
    } else {
        shell_printf(sh, "%s\n", hex);
    }
    keyload_warn(sh, "signkey", j->name, j->key, &t);
    return end(sh, j, NULL);
}

static bool signkey_step(shell_t *sh, void *arg, bool cancel) {
    signkey_job_t *j = arg;
    if (cancel)
        return end(sh, j, "stopped");
    if (files_card_changed(j->hold))
        return end(sh, j, FILES_CARD_CHANGED);
    if (j->state == SAY)
        return shell_job_room(sh, OUT_ROOM) ? say(sh, j) : true;
    // `signkey new x/` writes no file, as `> x/` writes none.
    const char *why = j->state != MAKE           ? read_key(sh, j)
                      : path_names_dir(j->name) ? fs_strerror(FS_ISDIR)
                                                : write_new(sh, j);
    if (why)
        return end(sh, j, why);
    j->state = j->state == MAKE ? READ : SAY;
    shell_job_ready(sh);
    return true;
}

static void cmd_signkey(shell_t *sh, int argc, char **argv) {
    bool making = argc > 1 && !strcmp(argv[1], "new"), public = argc > 1 && !strcmp(argv[1], "public");
    if (argc != (making || public ? 3 : 2) || argv[argc - 1][0] == '-') {
        shell_eprintf(sh, "usage: signkey <key.pem>\n       signkey new <key.pem>\n"
                          "       signkey public <key.pem>\n");
        shell_job_misused(sh);
        return;
    }
    const char *no = making ? health_keys_ready(HEALTH_GATE_KEYS) : NULL;
    if (no) {
        shell_eprintf(sh, "signkey: health check %s failed: no key is made (see 'health')\n", no);
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    const char *name = argv[argc - 1];
    size_t n = strlen(name) + 1;
    signkey_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + n);
    if (!j || !path_resolve(sh->cwd, name, j->path, sizeof(j->path))) {
        files_say(sh, 1, "signkey: ", name, ": ", j ? "path too long" : "out of memory", NULL);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    // Before a key is made: `signkey new nosuch/../k` writes nothing.
    fs_err_t walk = making ? asdir_dots(files_cred(sh), sh->cwd, name) : FS_OK;
    if (walk != FS_OK) {
        files_say(sh, 1, "signkey: ", name, ": ", fs_strerror(walk), NULL);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    memcpy(j->name, name, n);
    j->what = making ? NEW : public ? PUBLIC : HASH;
    j->state = making ? MAKE : READ;
    j->hold = files_hold();
    shell_run_job(sh, signkey_step, j);
}

const shell_cmd_t signkey_commands[] = {
    {"signkey", NULL, cmd_signkey, NULL, SHELL_PATH},
    {0},
};
