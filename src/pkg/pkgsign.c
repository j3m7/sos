// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgsign.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>

#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "pico/stdlib.h"

#include "core/health.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "pkg/bcryptkdf.h"
#include "pkg/pkgarea.h"
#include "pkg/pkgkeys.h"

#define STEP_US  20000              // work per job step before letting the main loop run
#define PASS_MIN 8                  // a copied file can be tried against as many guesses as somebody has time for
#define ROOM     600                // the longest answer

// Three pieces, each only while it is needed: `pkg build -s` compiles with the key open.
struct pkgsign {
    opensshkey_t *key;              // the file; NULL once it was opened
    bcryptkdf_t *kdf;               // of the passphrase; NULL before it is typed, and once the key is open
    uint8_t seed[32], pub[32];
    bool open;
    char by[OPENSSHKEY_NAME_MAX + 1];
    char sig[SSHSIG_TEXT_MAX];
};

static void drop(void *p, size_t len) {
    if (p)
        wc_ForceZero(p, len);
    heap_release(HEAP_FILES, p);
}

static void drop_opening(pkgsign_t *s) {
    drop(s->kdf, sizeof(*s->kdf));
    drop(s->key, sizeof(*s->key));
    s->kdf = NULL;
    s->key = NULL;
}

pkgsign_t *pkgsign_open(const fs_cred_t *who, const char *path, const char **why) {
    fs_err_t err;
    size_t len;
    char *text = pkgarea_read(who, path, OPENSSHKEY_TEXT_MAX, &len, &err);
    pkgsign_t *s = text ? heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*s)) : NULL;
    if (s)
        s->key = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*s->key));
    *why = !text           ? err == FS_INVAL ? "not an OpenSSH private key" : fs_strerror(err)
           : !s || !s->key ? "out of memory"
                           : opensshkey_read(text, len, s->key);
    heap_release(HEAP_FILES, text);
    if (*why) {
        pkgsign_free(s);
        return NULL;
    }
    return s;
}

void pkgsign_free(pkgsign_t *s) {
    if (s)
        drop_opening(s);
    drop(s, sizeof(*s));
}

const char *pkgsign_passphrase(pkgsign_t *s, char *pass) {
    size_t len = strlen(pass);
    if (!len)
        return "no passphrase given";
    if (!s->kdf)
        s->kdf = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*s->kdf));
    const char *why = NULL;
    if (!s->kdf)
        why = "out of memory";
    else if (!bcryptkdf_start(s->kdf, pass, len, s->key->salt, s->key->salt_len, s->key->rounds,
                              OPENSSHKEY_KDF))
        why = "the hash failed";
    wc_ForceZero(pass, len);        // the shell's line: it would stay there
    return why;
}

bool pkgsign_step(pkgsign_t *s, const char **why) {
    bool failed;
    *why = NULL;
    if (bcryptkdf_step(s->kdf, &failed))
        return true;
    *why = failed ? "the hash failed" : opensshkey_open(s->key, s->kdf->out, s->seed, s->by);
    memcpy(s->pub, s->key->pub, sizeof(s->pub));
    drop_opening(s);
    s->open = !*why;
    if (!s->by[0])
        pkgkeys_fingerprint(s->pub, s->by, sizeof(s->by));
    return false;
}

const char *pkgsign_sign(pkgsign_t *s, const char *text, size_t len, size_t *sig_len) {
    sshsig_t back;
    *sig_len = s->open ? sshsig_make(s->seed, s->pub, PKGKEYS_NS, text, len, s->sig) : 0;
    wc_ForceZero(s->seed, sizeof(s->seed));
    s->open = false;
    // Read as an install reads it: a key file whose two halves don't belong together signs nothing usable.
    if (!*sig_len || sshsig_read(s->sig, *sig_len, PKGKEYS_NS, &back) || !sshsig_good(&back, PKGKEYS_NS, text, len))
        return NULL;
    return s->sig;
}

const char *pkgsign_by(const pkgsign_t *s) {
    return s->by;
}

// --- pkg key new -----------------------------------------------------------------------------------

typedef struct {
    enum { SEAL, CHECK } state;
    bool made, made_pub;            // the files are ours, and not yet known to be good
    files_card_t card;
    files_hold_t hold;
    char path[PKGAREA_PATH], pub_path[PKGAREA_PATH + 4];
    char name[OPENSSHKEY_NAME_MAX + 1];
    char pass[SHELL_LINE_MAX];      // until it is typed again
    uint8_t salt[OPENSSHKEY_SALT];
    bcryptkdf_t kdf;
    uint8_t seed[32], pub[32];
    char text[OPENSSHKEY_TEXT_MAX];
} new_t;                            // in SRAM: it has the key

static bool new_end(shell_t *sh, new_t *n, const char *what, const char *why) {
    if (!files_card_changed(n->card)) {     // on another card nothing is ours
        if (n->made)
            (void)fs_remove(files_cred(sh), n->path);
        if (n->made_pub)
            (void)fs_remove(files_cred(sh), n->pub_path);
    }
    if (why) {
        files_say(sh, 1, "pkg key: ", what, ": ", why, NULL);
        files_say(sh, 1, "pkg key: no key made", NULL);
        shell_job_failed(sh);
    }
    if (n->hold)
        files_release(n->hold);
    wc_ForceZero(n, sizeof(*n));
    heap_release(HEAP_FILES, n);
    return false;
}

static const char *write_new(shell_t *sh, const char *path, const char *text, size_t len, uint32_t how, bool *made) {
    fs_file_t f;
    size_t put = 0;
    files_note_change(sh, path);
    fs_err_t err = fs_open(&f, files_cred(sh), path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | how);
    if (err != FS_OK)
        return err == FS_EXIST ? "exists; not replaced" : fs_strerror(err);
    *made = true;
    err = fs_write(&f, text, len, &put);
    if (err == FS_OK && put != len)
        err = FS_NOSPC;
    if (err == FS_OK)
        err = fs_sync(&f);
    fs_err_t closed = fs_close(&f);
    err = err == FS_OK ? closed : err;
    return err == FS_OK ? NULL : fs_strerror(err);
}

// The passphrase is worked in: draw the key and write it.
static const char *write_key(shell_t *sh, new_t *n) {
    uint32_t check;
    ed25519_key key;
    if (!random_bytes(NULL, n->seed, sizeof(n->seed)) || !random_bytes(NULL, (uint8_t *)&check, sizeof(check)))
        return "no random numbers";
    if (wc_ed25519_init(&key) != 0)
        return "the key couldn't be made";
    bool ok = wc_ed25519_import_private_only(n->seed, sizeof(n->seed), &key) == 0 &&
              wc_ed25519_make_public(&key, n->pub, sizeof(n->pub)) == 0;
    wc_ed25519_free(&key);
    size_t len = ok ? opensshkey_write(n->seed, n->pub, n->name, n->salt, check, n->kdf.out, n->text) : 0;
    return len ? write_new(sh, n->path, n->text, len, FS_O_PRIVATE, &n->made) : "the key couldn't be made";
}

// Read back from the card and opened, before it is called made.
static const char *check_key(shell_t *sh, new_t *n) {
    const char *why;
    uint8_t seed[32], pub[32];
    char name[OPENSSHKEY_NAME_MAX + 1];
    ed25519_key key;
    pkgsign_t *s = pkgsign_open(files_cred(sh), n->path, &why);
    if (!s)
        return why;
    why = opensshkey_open(s->key, n->kdf.out, seed, name);
    if (!why && wc_ed25519_init(&key) != 0)
        why = "the key couldn't be checked";
    if (!why) {
        bool ok = wc_ed25519_import_private_only(seed, sizeof(seed), &key) == 0 &&
                  wc_ed25519_make_public(&key, pub, sizeof(pub)) == 0 && !memcmp(pub, n->pub, sizeof(pub)) &&
                  !memcmp(seed, n->seed, sizeof(seed));
        wc_ed25519_free(&key);
        if (!ok)
            why = "it reads back as another key";
    }
    wc_ForceZero(seed, sizeof(seed));
    pkgsign_free(s);
    return why;
}

static bool new_step(shell_t *sh, void *arg, bool cancel) {
    new_t *n = arg;
    if (cancel)
        return new_end(sh, n, "stopped", shell_stop_reason(sh));
    if (files_card_changed(n->card))
        return new_end(sh, n, n->path, FILES_CARD_CHANGED);
    const char *why;
    if (n->state == SEAL) {
        uint64_t t0 = time_us_64();
        bool failed = false, more = true;
        for (unsigned round = 0; more && loop_step_more(t0, time_us_64(), STEP_US, round); round++)
            more = bcryptkdf_step(&n->kdf, &failed);
        why = failed ? "the hash failed" : more ? NULL : write_key(sh, n);
        if (why)
            return new_end(sh, n, n->path, why);
        if (!more)
            n->state = CHECK;
        shell_job_ready(sh);
        return true;
    }
    if (!shell_job_room(sh, ROOM))
        return true;
    why = check_key(sh, n);
    if (why)
        return new_end(sh, n, n->path, why);
    size_t len = opensshkey_public(n->pub, n->name, n->text);
    why = len ? write_new(sh, n->pub_path, n->text, len, 0, &n->made_pub) : "it couldn't be made";
    if (why)
        return new_end(sh, n, n->pub_path, why);
    n->made = n->made_pub = false;              // they stay
    char print[64];
    pkgkeys_fingerprint(n->pub, print, sizeof(print));
    files_say(sh, 0, print, "  ", n->name, NULL);
    files_say(sh, 0, "the key:         ", n->path, ", for you alone", NULL);
    files_say(sh, 0, "its public half: ", n->pub_path, ", for 'pkg key add' on each board", NULL);
    files_say(sh, 1, "Keep a copy of the key elsewhere: updates of what it signs need the same key.", NULL);
    return new_end(sh, n, NULL, NULL);
}

static void on_again(shell_t *sh, char *answer, void *arg) {
    new_t *n = arg;
    const char *why = !answer                            ? "stopped"
                      : strcmp(answer, n->pass) != 0     ? "the two passphrases differ"
                      : files_card_changed(n->card)      ? FILES_CARD_CHANGED
                      : !random_bytes(NULL, n->salt, sizeof(n->salt)) ? "no random numbers"
                      : !bcryptkdf_start(&n->kdf, n->pass, strlen(n->pass), n->salt, sizeof(n->salt),
                                         OPENSSHKEY_ROUNDS, OPENSSHKEY_KDF)
                          ? "the hash failed"
                          : NULL;
    wc_ForceZero(n->pass, sizeof(n->pass));
    if (answer)
        wc_ForceZero(answer, strlen(answer));   // the shell's line: it would stay there
    if (why) {
        new_end(sh, n, n->path, why);
        return;
    }
    n->hold = files_hold();
    files_say(sh, 1, "pkg key: making it: about ten seconds", NULL);
    shell_run_job(sh, new_step, n);
}

static void on_first(shell_t *sh, char *answer, void *arg) {
    new_t *n = arg;
    size_t len = answer ? strlen(answer) : 0;
    const char *why = !answer                   ? "stopped"
                      : len < PASS_MIN          ? "a passphrase has at least 8 characters"
                      : len >= sizeof(n->pass)  ? "the passphrase is too long"
                                                : NULL;
    if (!why)
        memcpy(n->pass, answer, len + 1);
    if (answer)
        wc_ForceZero(answer, len);
    if (why) {
        new_end(sh, n, n->path, why);
        return;
    }
    shell_ask(sh, "The passphrase again: ", true, on_again, n);
}

// The name: as given, or the user and the board, as ssh-keygen's.
static const char *take_name(shell_t *sh, const char *given, char name[OPENSSHKEY_NAME_MAX + 1]) {
    char prompt[SHELL_PROMPT_MAX];
    if (!given) {
        shell_prompt(sh, prompt);
        prompt[strcspn(prompt, "#> ")] = '\0';
        given = prompt;
    }
    size_t n = strlen(given);
    if (!n || n > OPENSSHKEY_NAME_MAX)
        return "a name has 1 to 64 characters";
    for (const char *c = given; *c; c++)
        if ((unsigned char)*c < ' ' || *c == 127)
            return "control character in the name";
    if (given[0] == ' ' || given[n - 1] == ' ')
        return "a space at an end of the name";
    memcpy(name, given, n + 1);
    return NULL;
}

bool pkgsign_command(shell_t *sh, int argc, char **argv) {
    if (argc < 3 || argc > 4 || strcmp(argv[1], "new") != 0 || !argv[2][0] || argv[2][0] == '-')
        return false;
    const char *no = health_keys_ready(HEALTH_GATE_KEYS);
    if (no) {
        shell_eprintf(sh, "pkg key: health check %s failed: no key is made (see 'health')\n", no);
        shell_job_failed(sh);
        return true;
    }
    if (!sdcard_mount(sh))
        return true;
    new_t *n = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*n));
    if (!n) {
        files_say(sh, 1, "pkg key: out of memory", NULL);
        shell_job_failed(sh);
        return true;
    }
    n->card = files_card();
    fs_stat_t *st = heap_alloc(HEAP_FILES, sizeof(*st));
    const char *what = argv[2], *why = !st ? "out of memory" : NULL;
    if (!why && !path_resolve(sh->cwd, argv[2], n->path, sizeof(n->path)))
        why = "path too long";
    if (!why) {
        snprintf(n->pub_path, sizeof(n->pub_path), "%s.pub", n->path);
        const char *const paths[] = {n->path, n->pub_path};
        for (unsigned i = 0; !why && i < 2; i++) {      // said before the passphrase is typed twice
            fs_err_t err = fs_stat(files_cred(sh), paths[i], st);
            what = paths[i];
            why = err == FS_OK ? "exists; not replaced" : err == FS_NOENT ? NULL : fs_strerror(err);
        }
    }
    heap_release(HEAP_FILES, st);
    if (!why) {
        what = argc == 4 ? argv[3] : "its name";
        why = take_name(sh, argc == 4 ? argv[3] : NULL, n->name);
    }
    if (why) {
        new_end(sh, n, what, why);
        return true;
    }
    shell_eprintf(sh, "A new key to sign packages with. Whoever has the file and its passphrase can sign as you.\n");
    shell_ask(sh, "Passphrase: ", true, on_first, n);
    return true;
}
