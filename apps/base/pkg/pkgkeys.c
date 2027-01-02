// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgkeys.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "pkg/pkgarea.h"
#include "shell/termtext.h"

// --- judging -------------------------------------------------------------------------------------

fs_err_t pkgkeys_load(const fs_cred_t *who, pkgkeys_t *k) {
    fs_err_t err;
    k->text = pkgarea_read(who, CARD_PKG_KEYS, PKGKEYS_MAX, &k->len, &err);
    return err == FS_NOENT || err == FS_NOPATH ? FS_OK : err;
}

void pkgkeys_free(pkgkeys_t *k) {
    heap_release(HEAP_FILES, k->text);
    *k = (pkgkeys_t){0};
}

void pkgkeys_fingerprint(const uint8_t key[32], char *out, size_t cap) {
    static const char type[] = "ssh-ed25519";
    uint8_t blob[4 + sizeof(type) - 1 + 4 + 32] = {0};
    blob[3] = sizeof(type) - 1;
    memcpy(blob + 4, type, sizeof(type) - 1);
    blob[4 + sizeof(type) - 1 + 3] = 32;
    memcpy(blob + sizeof(blob) - 32, key, 32);
    uint8_t digest[WC_SHA256_DIGEST_SIZE], text[48];       // as ssh-keygen shows it
    word32 n = sizeof(text);
    bool ok = wc_Sha256Hash(blob, sizeof(blob), digest) == 0 && Base64_Encode_NoNl(digest, sizeof(digest), text, &n) == 0;
    snprintf(out, cap, "SHA256:%.43s", ok ? (const char *)text : "?");
}

void pkgkeys_judge(const pkgkeys_t *k, const char *sig, size_t sig_len, const char *text, size_t len,
                   pkgsig_verdict_t *v) {
    sshsig_t s;
    sshsig_key_t key;
    *v = (pkgsig_verdict_t){.is = PKGSIG_NONE};
    if (!sig_len)
        return;
    v->is = PKGSIG_BAD;
    v->why = sshsig_read(sig, sig_len, PKGKEYS_NS, &s);
    if (!v->why && !sshsig_good(&s, PKGKEYS_NS, text, len))
        v->why = "the signature isn't this package's";
    if (v->why)
        return;
    bool trusted = k->text && sshsig_trusted(k->text, k->len, s.key, &key);
    v->is = trusted ? PKGSIG_GOOD : PKGSIG_UNKNOWN;
    if (trusted && key.name[0])
        strcpy(v->by, key.name);
    else
        pkgkeys_fingerprint(s.key, v->by, sizeof(v->by));
}

// --- the command ---------------------------------------------------------------------------------

void pkg_say(shell_t *sh, int err, ...) {
    void (*put)(shell_t *, const char *, size_t) = err ? shell_ewrite : shell_write;
    va_list ap;
    va_start(ap, err);
    for (const char *p; (p = va_arg(ap, const char *));) {
        char piece[64];
        if (!strcmp(p, "\n"))
            put(sh, p, 1);
        else
            while (termtext_piece(piece, sizeof(piece), &p))
                put(sh, piece, strlen(piece));
    }
    va_end(ap);
    put(sh, "\n", 1);
}

static void refuse(shell_t *sh, const char *what, const char *why) {
    pkg_say(sh, 1, "pkg key: ", what, ": ", why, NULL);
    shell_job_failed(sh);
}

static bool load(shell_t *sh, pkgkeys_t *k) {
    fs_err_t err = pkgkeys_load(files_cred(sh), k);
    if (err != FS_OK)
        refuse(sh, CARD_PKG_KEYS, fs_strerror(err));
    return err == FS_OK;
}

static void list(shell_t *sh) {
    pkgkeys_t k;
    if (!load(sh, &k))
        return;
    sshsig_key_t key = {0};
    unsigned n = 0;
    for (size_t at = 0; k.text && sshsig_next_key(k.text, k.len, &at, &key); n++) {
        char print[64];
        if (key.ok) {
            pkgkeys_fingerprint(key.key, print, sizeof(print));
            pkg_say(sh, 0, print, "  ", key.name[0] ? key.name : "(no name)", NULL);
        } else {
            snprintf(print, sizeof(print), "line %u", key.line);
            pkg_say(sh, 1, CARD_PKG_KEYS ": ", print, ": not an ssh-ed25519 key; passed over", NULL);
        }
    }
    if (!n)
        shell_eprintf(sh, "no trusted keys: only root can add one, with 'pkg key add <file>'\n");
    pkgkeys_free(&k);
}

static bool by_name(const pkgkeys_t *k, const char *name, sshsig_key_t *key) {
    *key = (sshsig_key_t){0};
    for (size_t at = 0; k->text && sshsig_next_key(k->text, k->len, &at, key);)
        if (key->ok && !strcmp(key->name, name))
            return true;
    return false;
}

// The keys file as `text`, in one step: whenever the power goes, it is the old one or the new one. The caller has the lock, so a .part
// that is there is from a run that was cut short.
static bool save(shell_t *sh, const char *text, size_t len) {
    static const char part[] = CARD_PKG_KEYS ".part";
    const fs_cred_t *who = files_cred(sh);
    fs_file_t f;
    size_t put;
    fs_err_t err = files_make_dirs(who, CARD_PKG_CONF, true);
    if (err == FS_OK)
        err = fs_remove(who, part);
    if (err == FS_OK || err == FS_NOENT)
        err = fs_open(&f, who, part, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err == FS_OK) {
        err = fs_write(&f, text, len, &put);
        if (err == FS_OK)
            err = fs_sync(&f);
        fs_err_t closed = fs_close_as(&f, who, NULL, FS_MODE_FILE);
        err = err == FS_OK ? closed : err;
        if (err == FS_OK)
            err = fs_rename(who, part, CARD_PKG_KEYS, FS_RENAME_REPLACE);
        if (err != FS_OK)
            (void)fs_remove(who, part);
    }
    if (err != FS_OK)
        refuse(sh, CARD_PKG_KEYS, fs_strerror(err));
    return err == FS_OK;
}

// Root's changes of the keys, one at a time with each other and with an install.
static bool lock(shell_t *sh, fs_file_t *f) {
    pkgarea_t system;
    pkgarea_system(&system, files_cred(sh));
    fs_err_t err = pkgarea_lock(&system, f, true);
    if (err != FS_OK)
        refuse(sh, CARD_PKG_KEYS, err == FS_BUSY ? PKGAREA_BUSY : fs_strerror(err));
    return err == FS_OK;
}

typedef struct {
    files_card_t card;
    uint8_t key[32];
    size_t len;
    char print[64];
    char name[SSHSIG_KEY_NAME_MAX + 1];
    char line[SSHSIG_KEY_NAME_MAX + 128];   // as it goes into the file, its '\n' too
} adding_t;

// Why this key can't join those in `k`, or NULL. A name is one key's.
static const char *clash(const pkgkeys_t *k, const uint8_t key[32], const char *name) {
    sshsig_key_t other;
    if (k->text && sshsig_trusted(k->text, k->len, key, &other))
        return "trusted already";
    return by_name(k, name, &other) ? "another key has this name" : NULL;
}

static void add(shell_t *sh, const adding_t *a) {
    pkgkeys_t k;
    if (!load(sh, &k))
        return;
    const char *why = clash(&k, a->key, a->name);       // as the file is now, after the question
    if (why) {
        refuse(sh, a->name, why);
        pkgkeys_free(&k);
        return;
    }
    // Behind what is there; a last line cut short by an editor gets its end first.
    bool end = k.len && k.text[k.len - 1] != '\n';
    size_t len = k.len + end + a->len;
    char *text = len <= PKGKEYS_MAX ? heap_alloc_in(HEAP_FILES, HEAP_BULK, len) : NULL;
    if (!text) {
        refuse(sh, CARD_PKG_KEYS, len <= PKGKEYS_MAX ? fs_strerror(FS_NOMEM) : "full");
    } else {
        if (k.len)
            memcpy(text, k.text, k.len);
        if (end)
            text[k.len] = '\n';
        memcpy(text + k.len + end, a->line, a->len);
        if (save(sh, text, len)) {
            shell_log_change(sh, "key %s trusted: %s", a->print, a->name);
            pkg_say(sh, 1, "packages signed by ", a->name, " can be installed", NULL);
        }
        heap_release(HEAP_FILES, text);
    }
    pkgkeys_free(&k);
}

static void on_answer(shell_t *sh, char *answer, void *arg) {
    adding_t *a = arg;
    if (!answer || strcmp(answer, "yes") != 0) {
        shell_eprintf(sh, "nothing changed\n");
        shell_job_failed(sh);
    } else if (files_card_changed(a->card)) {
        refuse(sh, CARD_PKG_KEYS, FILES_CARD_CHANGED);
    } else {
        fs_file_t held;
        if (lock(sh, &held)) {
            add(sh, a);
            (void)fs_close(&held);
        }
    }
    heap_release(HEAP_FILES, a);
}

// Why the one key in `text` can't be added, or NULL with `a` filled in.
static const char *take(const pkgkeys_t *k, const char *text, size_t len, adding_t *a) {
    sshsig_key_t key = {0};
    size_t at = 0;
    if (!sshsig_next_key(text, len, &at, &key) || !key.ok)
        return "not an ssh-ed25519 public key";
    size_t end = at;
    unsigned lines = 0;
    for (sshsig_key_t more = {0}; sshsig_next_key(text, len, &at, &more);)
        lines++;
    if (lines)
        return "more than one key";
    if (!key.name[0])
        return "the key has no name: put one behind it, after a space";
    const char *why = clash(k, key.key, key.name);
    if (why)
        return why;
    size_t from = end;                              // the key's own line, without its end
    while (from && (text[from - 1] == '\n' || text[from - 1] == '\r'))
        from--;
    end = from;
    while (from && text[from - 1] != '\n')
        from--;
    if (end - from + 2 > sizeof(a->line))
        return "its name is too long";
    memcpy(a->line, text + from, end - from);
    a->line[end - from] = '\n';
    a->len = end - from + 1;
    memcpy(a->key, key.key, sizeof(a->key));
    strcpy(a->name, key.name);
    pkgkeys_fingerprint(key.key, a->print, sizeof(a->print));
    return NULL;
}

static void ask_add(shell_t *sh, const char *arg) {
    char path[PKGAREA_PATH];
    if (!path_resolve(sh->cwd, arg, path, sizeof(path))) {
        refuse(sh, arg, "path too long");
        return;
    }
    pkgkeys_t k;
    if (!load(sh, &k))
        return;
    size_t len;
    fs_err_t err;
    char *text = pkgarea_read(files_cred(sh), path, PKGKEYS_MAX, &len, &err);
    adding_t *a = heap_zalloc(HEAP_FILES, sizeof(*a));
    const char *why = !text ? fs_strerror(err) : !a ? fs_strerror(FS_NOMEM) : take(&k, text, len, a);
    heap_release(HEAP_FILES, text);
    pkgkeys_free(&k);
    if (why || !a) {
        heap_release(HEAP_FILES, a);
        refuse(sh, arg, why);
        return;
    }
    a->card = files_card();
    pkg_say(sh, 1, a->print, "  ", a->name, NULL);
    shell_eprintf(sh, "Whoever has this key can give this board programs, root's too.\n");
    shell_ask(sh, "Trust it? Type 'yes': ", false, on_answer, a);
}

static void cut_line(pkgkeys_t *k, unsigned line) {
    size_t at = 0, next = 0;
    for (unsigned n = 0; n < line; n++) {
        at = next;
        const char *nl = memchr(k->text + at, '\n', k->len - at);
        next = nl ? (size_t)(nl - k->text) + 1 : k->len;
    }
    memmove(k->text + at, k->text + next, k->len - next);
    k->len -= next - at;
}

// Every key of that name out of `k` (an editor can give one name to several), each with every line that
// has it: under a second name it would still be trusted. How many keys.
static unsigned take_out(pkgkeys_t *k, const char *name, shell_t *sh) {
    sshsig_key_t key, each;
    unsigned n = 0;
    for (; by_name(k, name, &key); n++) {
        while (sshsig_trusted(k->text, k->len, key.key, &each))
            cut_line(k, each.line);
        char print[64];
        pkgkeys_fingerprint(key.key, print, sizeof(print));
        if (sh)
            shell_log_change(sh, "key %s no longer trusted: %s", print, name);
    }
    return n;
}

static void drop(shell_t *sh, const char *name) {
    pkgkeys_t k, was = {0};             // `was`: for the log, once the file is saved
    fs_file_t held;
    if (!lock(sh, &held))
        return;
    if (load(sh, &k)) {
        unsigned n = take_out(&k, name, NULL);
        bool saved = n && load(sh, &was) && save(sh, k.text, k.len);
        if (saved)
            take_out(&was, name, sh);
        if (!n)
            refuse(sh, name, "no such key");
        else if (saved && n == 1)
            shell_eprintf(sh, "removed; what it signed stays installed ('pkg list' marks it)\n");
        else if (saved)
            shell_eprintf(sh, "%u keys removed; what they signed stays installed ('pkg list' marks it)\n", n);
        pkgkeys_free(&was);
        pkgkeys_free(&k);
    }
    (void)fs_close(&held);
}

bool pkgkeys_command(shell_t *sh, int argc, char **argv) {
    bool adds = argc == 3 && !strcmp(argv[1], "add"), drops = argc == 3 && !strcmp(argv[1], "remove");
    if (argc != 1 && !adds && !drops)
        return false;
    if (argc > 1 && !shell_is_root(sh)) {
        shell_refuse_root(sh, adds ? "pkg key add" : "pkg key remove");
        return true;
    }
    if (!sdcard_mount(sh))
        return true;
    if (adds)
        ask_add(sh, argv[2]);
    else if (drops)
        drop(sh, argv[2]);
    else
        list(sh);
    return true;
}
