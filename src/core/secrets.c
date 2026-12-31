// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See secrets.h. The files are SOS's own, so they are read and written as FS_SYSTEM: a path is made of the shell's
// or the program's uid and a checked name, never of what somebody typed.

#include "core/secrets.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/random.h"
#include "core/seal.h"
#include "fs/fs.h"
#include "core/mailkey.h"

#define FORMAT     "SOS sealed secret 1\n"
#define PATH_MAX_S 64                   // /var/conf/secrets/65535/ + a name + ".new"
#define SEALED_MAX (SECRET_LEN_MAX + SEALER_OVERHEAD)
#define SERVER_LINE (7 + SECRET_HOST_MAX + 1 + 5 + 1)       // "server ", the host, ':', the port, its end
#define SERVERS_TEXT (SECRET_SERVERS_MAX * SERVER_LINE)
#define FILE_MAX   (sizeof FORMAT + SERVERS_TEXT + 7 + 2 * SEALED_MAX + 1)
#define AAD_MAX    (sizeof FORMAT + 12 + 6 + SECRET_NAME_MAX + SERVERS_TEXT)

_Static_assert(sizeof CARD_SECRETS + 1 + 5 + 1 + SECRET_NAME_MAX + 4 <= PATH_MAX_S, "paths fit");
_Static_assert(MAILKEY_LEN == SEAL_KEY_LEN, "key sizes");

typedef struct {
    char host[SECRET_HOST_MAX + 1];     // lower case
    uint16_t port;
} server_t;

// One secret and what working on it takes: too much for the stack, and SRAM, since the secret passes through it.
typedef struct {
    uint16_t uid;
    char name[SECRET_NAME_MAX + 1];
    unsigned servers;
    server_t server[SECRET_SERVERS_MAX];
    size_t sealed_len;
    uint8_t sealed[SEALED_MAX];
    char prompt[SECRET_NAME_MAX + 16];
    char aad[AAD_MAX];
    char text[FILE_MAX + 1];
    char plain[SECRET_LEN_MAX + 1];
} secret_t;

static secret_t *take(uint16_t uid) {
    secret_t *s = heap_zalloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof *s);
    if (s)
        s->uid = uid;
    return s;
}

static void give(secret_t *s) {
    if (s)
        keyprov_wipe(s, sizeof *s);
    heap_release(HEAP_SHELL, s);
}

// --- names and servers --------------------------------------------------------------------------------

static bool name_ok(const char *s) {
    size_t n = strnlen(s, SECRET_NAME_MAX + 1);
    return n && n <= SECRET_NAME_MAX && strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-") == n;
}

// "<host>:<port>", n bytes. The one spelling a file has is what this makes of it.
static bool server_of(const char *s, size_t n, server_t *v) {
    const char *colon = memchr(s, ':', n);
    size_t host = colon ? (size_t)(colon - s) : 0, digits = n - host - 1;
    if (!host || host > SECRET_HOST_MAX || !digits || digits > 5 || colon[1] == '0')
        return false;
    memset(v, 0, sizeof *v);
    for (size_t i = 0; i < host; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'))
            return false;
        v->host[i] = c;
    }
    unsigned port = 0;
    for (size_t i = 0; i < digits; i++) {
        if (colon[1 + i] < '0' || colon[1 + i] > '9')
            return false;
        port = 10 * port + (unsigned)(colon[1 + i] - '0');
    }
    v->port = (uint16_t)port;
    return port <= UINT16_MAX;
}

static size_t servers_text(const secret_t *s, char *out, size_t cap) {
    size_t n = 0;
    for (unsigned i = 0; i < s->servers; i++)
        n += (size_t)snprintf(out + n, cap - n, "server %s:%u\n", s->server[i].host, (unsigned)s->server[i].port);
    return n;                           // it fits: SERVERS_TEXT
}

static bool is_for(const secret_t *s, const char *host, uint16_t port) {
    for (unsigned i = 0; i < s->servers; i++)
        if (s->server[i].port == port && !strcasecmp(s->server[i].host, host))
            return true;
    return false;
}

// --- the seal ----------------------------------------------------------------------------------------

static size_t bound(secret_t *s) {
    size_t n = (size_t)snprintf(s->aad, sizeof s->aad, FORMAT "owner=%u\nname=%s\n", (unsigned)s->uid, s->name);
    return n + servers_text(s, s->aad + n, sizeof s->aad - n);
}

static bool seal(secret_t *s, const char *plain, size_t n) {
    seal_ctx_t ctx = { .have_key = true, .random = random_bytes };
    bool ok = mailkey_derive(MAILKEY_SECRETS, ctx.key) &&
              seal_seal(&ctx, (const uint8_t *)s->aad, bound(s), (const uint8_t *)plain, n, s->sealed);
    seal_wipe(&ctx);
    s->sealed_len = ok ? n + SEALER_OVERHEAD : 0;
    return ok;
}

// Into s->plain, a C string.
static secret_result_t unseal(secret_t *s) {
    seal_ctx_t ctx = { .have_key = true };
    memset(s->plain, 0, sizeof s->plain);
    bool ok = mailkey_derive(MAILKEY_SECRETS, ctx.key), tried = !ok;       // no key: it won't open, now or later
    if (ok) {
        ok = seal_open(&ctx, (const uint8_t *)s->aad, bound(s), s->sealed, s->sealed_len, (uint8_t *)s->plain);
        tried = ctx.tried;
    }
    seal_wipe(&ctx);
    return ok ? SECRET_OK : tried ? SECRET_SHUT : SECRET_NO_MEMORY;
}

// --- the file ----------------------------------------------------------------------------------------

static void path_of(uint16_t uid, const char *name, const char *suffix, char out[PATH_MAX_S]) {
    snprintf(out, PATH_MAX_S, CARD_SECRETS "/%u/%s%s", (unsigned)uid, name, suffix);
}

static size_t format(secret_t *s) {
    size_t n = (size_t)snprintf(s->text, sizeof s->text, FORMAT);
    n += servers_text(s, s->text + n, sizeof s->text - n);
    n += (size_t)snprintf(s->text + n, sizeof s->text - n, "sealed ");
    for (size_t i = 0; i < s->sealed_len; i++)
        n += (size_t)snprintf(s->text + n, sizeof s->text - n, "%02x", s->sealed[i]);
    s->text[n++] = '\n';
    return n;
}

static int hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// s->text, n bytes. False: not such a file.
static bool parse(secret_t *s, size_t n) {
    const char *at = s->text, *end = s->text + n;
    if (n < sizeof FORMAT - 1 || memcmp(at, FORMAT, sizeof FORMAT - 1))
        return false;
    at += sizeof FORMAT - 1;
    s->servers = 0;
    s->sealed_len = 0;
    while (at < end) {
        const char *stop = memchr(at, '\n', (size_t)(end - at));
        if (!stop || stop - at < 7)
            return false;
        const char *v = at + 7;
        size_t len = (size_t)(stop - v);
        if (!memcmp(at, "server ", 7)) {
            if (s->servers == SECRET_SERVERS_MAX || !server_of(v, len, &s->server[s->servers]))
                return false;
            s->servers++;
        } else if (!memcmp(at, "sealed ", 7)) {
            if (stop + 1 != end || len % 2 || len / 2 <= SEALER_OVERHEAD || len / 2 > SEALED_MAX)
                return false;
            for (size_t i = 0; i < len / 2; i++) {
                int hi = hex(v[2 * i]), lo = hex(v[2 * i + 1]);
                if (hi < 0 || lo < 0)
                    return false;
                s->sealed[i] = (uint8_t)(hi << 4 | lo);
            }
            s->sealed_len = len / 2;
        } else {
            return false;
        }
        at = stop + 1;
    }
    return s->servers && s->sealed_len;
}

static bool no_such(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// The file of s->uid and s->name into s. *err is the layer's; SECRET_FAILED with FS_OK: not such a file.
static secret_result_t load(secret_t *s, fs_err_t *err) {
    char path[PATH_MAX_S];
    fs_file_t f;
    size_t n = 0;
    path_of(s->uid, s->name, "", path);
    *err = fs_open(&f, &FS_SYSTEM, path, FS_O_READ);
    if (no_such(*err))
        return SECRET_NONE;
    if (*err == FS_OK) {
        *err = fs_read(&f, s->text, sizeof s->text, &n);
        fs_close(&f);
    }
    return *err == FS_OK && n < sizeof s->text && parse(s, n) ? SECRET_OK : SECRET_FAILED;
}

static fs_err_t save(secret_t *s) {
    char path[PATH_MAX_S], part[PATH_MAX_S];
    snprintf(path, sizeof path, CARD_SECRETS "/%u", (unsigned)s->uid);
    fs_err_t err = fs_mkdir_flags(&FS_SYSTEM, CARD_SECRETS, FS_O_PRIVATE);
    if (err == FS_OK || err == FS_EXIST)
        err = fs_mkdir_flags(&FS_SYSTEM, path, FS_O_PRIVATE);
    if (err != FS_OK && err != FS_EXIST)
        return err;
    path_of(s->uid, s->name, "", path);
    path_of(s->uid, s->name, ".new", part);
    fs_remove(&FS_SYSTEM, part);                // left by a save that was cut off
    fs_file_t f;
    size_t n = format(s), put = 0;
    err = fs_open(&f, &FS_SYSTEM, part, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK)
        return err;
    err = fs_write(&f, s->text, n, &put);
    if (err == FS_OK && put != n)
        err = FS_NOSPC;
    if (err == FS_OK)
        err = fs_sync(&f);
    fs_err_t closed = fs_close(&f);
    if (err == FS_OK)
        err = closed;
    if (err == FS_OK)
        err = fs_rename(&FS_SYSTEM, part, path, 0);
    if (err != FS_OK)
        fs_remove(&FS_SYSTEM, part);
    return err;
}

secret_result_t secrets_open(uint16_t uid, const char *name, const char *host, uint16_t port,
                             char out[SECRET_LEN_MAX + 1]) {
    memset(out, 0, SECRET_LEN_MAX + 1);
    if (!name_ok(name))
        return SECRET_NONE;
    secret_t *s = take(uid);
    if (!s)
        return SECRET_NO_MEMORY;
    snprintf(s->name, sizeof s->name, "%s", name);
    fs_err_t err;
    secret_result_t r = load(s, &err);
    if (r == SECRET_OK && !is_for(s, host, port))
        r = SECRET_OTHER_SERVER;
    if (r == SECRET_OK)
        r = unseal(s);
    if (r == SECRET_OK)
        memcpy(out, s->plain, sizeof s->plain);
    give(s);
    return r;
}

// --- the command -------------------------------------------------------------------------------------

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "secret: %s\n", why);
    shell_job_failed(sh);
}

// The names in the user's directory, up to SECRET_COUNT_MAX: how many.
static unsigned names(uint16_t uid, char (*out)[SECRET_NAME_MAX + 1], fs_err_t *err) {
    char path[PATH_MAX_S];
    fs_dir_t d;
    fs_stat_t *st = heap_alloc_in(HEAP_SHELL, HEAP_BULK, sizeof *st);
    unsigned n = 0;
    snprintf(path, sizeof path, CARD_SECRETS "/%u", (unsigned)uid);
    *err = st ? fs_opendir(&d, &FS_SYSTEM, path) : FS_NOMEM;
    if (*err == FS_OK) {
        // Only the firmware writes here, so what isn't a name is a cut save's one file or two.
        while (n < SECRET_COUNT_MAX && (*err = fs_readdir_name(&d, st)) == FS_OK && st->name[0])
            if (name_ok(st->name))
                memcpy(out[n++], st->name, strlen(st->name) + 1);
        fs_closedir(&d);
    } else if (no_such(*err)) {
        *err = FS_OK;
    }
    heap_release(HEAP_SHELL, st);
    return n;
}

typedef char names_t[SECRET_COUNT_MAX][SECRET_NAME_MAX + 1];

// Why the user can't have a secret of this name, or NULL.
static const char *no_place(uint16_t uid, const char *name) {
    names_t *all = heap_alloc_in(HEAP_SHELL, HEAP_BULK, sizeof *all);
    fs_err_t err = FS_NOMEM;
    unsigned n = all ? names(uid, *all, &err) : 0;
    const char *why = err != FS_OK ? fs_strerror(err) : n == SECRET_COUNT_MAX ? "32 secrets are the most" : NULL;
    for (unsigned i = 0; i < n; i++)
        if (!strcmp((*all)[i], name))
            why = "there is one of that name ('secret remove' it first)";
    heap_release(HEAP_SHELL, all);
    return why;
}

static void got_secret(shell_t *sh, char *answer, void *arg) {
    secret_t *s = arg;
    size_t n = answer ? strlen(answer) : 0;
    const char *why = NULL;
    if (!answer)
        why = "cancelled";
    else if (!n)
        why = "nothing was typed";
    else if (n > SECRET_LEN_MAX)
        why = "too long: 255 bytes at most";
    for (size_t i = 0; i < n && !why; i++)
        if ((unsigned char)answer[i] < ' ' || answer[i] == 0x7f)
            why = "it has a control character in it";
    if (!why)
        why = no_place(s->uid, s->name);        // another session may have added some meanwhile
    if (!why && !seal(s, answer, n))
        why = "sealing it failed";
    if (answer)
        keyprov_wipe(answer, n);
    if (!why) {
        fs_err_t err = save(s);
        why = err != FS_OK ? fs_strerror(err) : NULL;
    }
    if (why)
        failed(sh, why);
    else
        shell_printf(sh, "saved '%s'\n", s->name);
    give(s);
}

static void add(shell_t *sh, int argc, char **argv) {
    const char *why = mailkey_unavailable();
    secret_t *s = why ? NULL : take(shell_uid(sh));
    if (!why && !s)
        why = "out of memory";
    if (!why && !name_ok(argv[0]))
        why = "a name is 1 to 31 of a-z, 0-9 and '-'";
    if (!why && argc - 1 > SECRET_SERVERS_MAX)
        why = "four servers at most";
    for (int i = 1; i < argc && !why; i++)
        if (!server_of(argv[i], strlen(argv[i]), &s->server[s->servers++]))
            why = "a server is <host>:<port>";
    if (!why)
        why = no_place(shell_uid(sh), argv[0]);
    if (why) {
        failed(sh, why);
        give(s);
        return;
    }
    snprintf(s->name, sizeof s->name, "%s", argv[0]);
    snprintf(s->prompt, sizeof s->prompt, "Secret '%s': ", s->name);
    shell_ask(sh, s->prompt, true, got_secret, s);
}

static void list(shell_t *sh) {
    secret_t *s = take(shell_uid(sh));
    names_t *all = heap_alloc_in(HEAP_SHELL, HEAP_BULK, sizeof *all);
    fs_err_t err = FS_NOMEM;
    unsigned n = s && all ? names(shell_uid(sh), *all, &err) : 0;
    for (unsigned i = 0; i < n; i++) {
        fs_err_t why;
        memcpy(s->name, (*all)[i], sizeof s->name);
        secret_result_t r = load(s, &why);
        shell_printf(sh, "%s", s->name);
        for (unsigned k = 0; r == SECRET_OK && k < s->servers; k++)
            shell_printf(sh, " %s:%u", s->server[k].host, (unsigned)s->server[k].port);
        if (r != SECRET_OK)
            shell_printf(sh, "  (%s)", why != FS_OK ? fs_strerror(why) : "not a secret's file");
        else if (unseal(s) == SECRET_SHUT)
            shell_printf(sh, "  (doesn't open any more: remove it, then add it again)");
        keyprov_wipe(s->plain, sizeof s->plain);
        shell_printf(sh, "\n");
    }
    if (err != FS_OK)
        failed(sh, fs_strerror(err));
    else if (!n)
        shell_printf(sh, "no secrets\n");
    heap_release(HEAP_SHELL, all);
    give(s);
}

static void forget(shell_t *sh, const char *name) {
    char path[PATH_MAX_S];
    fs_err_t err = FS_NOENT;
    if (name_ok(name)) {
        path_of(shell_uid(sh), name, "", path);
        err = fs_remove(&FS_SYSTEM, path);
    }
    if (err != FS_OK)
        failed(sh, no_such(err) ? "no such secret" : fs_strerror(err));
}

static void secret_command(shell_t *sh, int argc, char **argv) {
    if (!shell_uid(sh))
        failed(sh, "root has none: they are for the programs of other users");
    else if (argc >= 4 && !strcmp(argv[1], "add"))
        add(sh, argc - 2, argv + 2);
    else if (argc == 2 && !strcmp(argv[1], "list"))
        list(sh);
    else if (argc == 3 && !strcmp(argv[1], "remove"))
        forget(sh, argv[2]);
    else {
        shell_eprintf(sh, "usage: secret add <name> <host>:<port> [<host>:<port>...]\n"
                          "       secret list | remove <name>\n");
        shell_job_misused(sh);
    }
}

static const shell_word_t words[] = {
    {"add", NULL, 0}, {"list", NULL, 0}, {"remove", NULL, 0}, {NULL, NULL, 0},
};
const shell_cmd_t secret_commands[] = {
    {"secret", NULL, secret_command, words, 0},
    {0},
};
