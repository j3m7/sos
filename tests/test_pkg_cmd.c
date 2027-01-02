// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `pkg` command (apps/base/pkg/pkgcmd.c, pkgarea.c, pkgkeys.c) over the file layer's backend in memory, and over ext4
// as its twin, with a scripted HTTP client. The archives are made and signed here (tests/test_pkg.c holds the
// signatures to OpenSSH's own). docs/design/packages.md §4 to §7.

#include <zlib.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>
#include <wolfssl/wolfcrypt/sha512.h>

#include "pkg/pkgcmd.h"
#include "pkg/opensshkey.h"
#include "pkg/host.h"
#include "pkg/pkgpack.h"
#define HOST_COMMANDS pkg_commands
#include "core/cardpaths.h"
#include "files/gz.h"
#include "net/http.h"
#include "test.h"
#include "unz_late.h"
#include "unzip_host.h"

#define REPOSITORY "https://raw.githubusercontent.com/j3m7/sos/packages/"

// --- the rest of the shell ------------------------------------------------------------------------

static char logged[1024];               // what pkg/host.c gives to SOS_CALL_LOG
void shell_log_change(const shell_t *s, const char *fmt, ...) {
    (void)s;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n, fmt, ap);
    va_end(ap);
}

void shell_refuse_root(shell_t *s, const char *what) {
    shell_eprintf(s, "%s: needs root\n", what);
    shell_job_failed(s);
}

static void (*on_wait)(void);
static unsigned net_waits;          // steps that ended to wait for the network
void shell_job_wait_event(shell_t *s, uint32_t classes, uint64_t until_us) {
    (void)s, (void)until_us;
    net_waits += (classes & WAKE_NET) != 0;
    if (on_wait)
        on_wait();
    if (unz_late_waits)
        unz_late_waits(classes);
}

// The two below stand in for the program's own (apps/tar/card.c, apps/base/pkg/host.c), for when pkg calls them and what it does with
// an error. The program's pkg_put_program() has its test in test_tar.c; apps/base/tests/pkg.sh runs all of it.
// A program (root's, 0755) before it gets its name: with the group of the one it replaces, and without what was taken from that. So one
// that root closed, to all or to a group, stays so over an update, also if that was while the update waited to be finished.
// Its own frame: the fs_stat_t.
static __attribute__((noinline)) fs_err_t as_closed(const fs_cred_t *who, const char *from, const char *to) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, to, &st);
    if (err != FS_OK)
        return err == FS_NOENT || err == FS_NOPATH ? FS_OK : err;
    if (st.kind != FS_KIND_FILE)
        return FS_OK;
    if (who->uid == 0 && st.gid != 0)           // in a home the files are its user's
        err = fs_set_owner(who, from, 0, st.gid);
    return err != FS_OK || (st.mode & 0755) == 0755 ? err : fs_set_mode(who, from, st.mode & 0755);
}

fs_err_t pkg_put_program(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = as_closed(who, from, to);
    return err == FS_OK ? fs_rename(who, from, to, FS_RENAME_REPLACE) : err;
}

static const char *not_ready;
const char *pkg_key_random(void *to, size_t len) {
    static uint8_t next;
    for (size_t i = 0; i < len; i++)
        ((uint8_t *)to)[i] = next++;
    return not_ready;
}

static shell_answer_fn ask_fn;
static bool ask_secret;
static void *ask_arg;
void shell_ask(shell_t *s, const char *prompt, bool secret, shell_answer_fn fn, void *arg) {
    (void)s, (void)prompt;
    ask_secret = secret;
    ask_fn = fn;
    ask_arg = arg;
}

static void answer(const char *text) {
    char line[16];
    snprintf(line, sizeof(line), "%s", text ? text : "");
    shell_answer_fn fn = ask_fn;
    ask_fn = NULL;
    CHECK(fn != NULL);
    size_t n = strlen(line);
    bool secret = ask_secret;
    if (fn)
        fn(&sh, text ? line : NULL, ask_arg);
    for (size_t i = 0; secret && text && i < n; i++)
        CHECK_EQ(line[i], 0);                   // the shell doesn't wipe its line: who asked for a secret does
}

// --- a scripted HTTP client ------------------------------------------------------------------------

typedef struct {
    char name[80];                  // behind the repository's URL
    uint8_t *data;
    size_t len;
} served_t;
static served_t served[32];
static unsigned served_n, requests;
static const char *repository = REPOSITORY;

struct http_req {
    const served_t *what;
    size_t pos;
    bool waited;
};
static struct http_req request;
static bool request_open;

http_req_t *http_start(const http_opts_t *o, const char **err) {
    (void)err;
    CHECK(!request_open);
    CHECK_EQ(o->max_redirects, 0);
    CHECK(!o->allow_plain);
    requests++;
    request = (struct http_req){0};
    request_open = true;
    size_t n = strlen(repository);
    CHECK(!strncmp(o->url, repository, n));
    for (unsigned i = 0; i < served_n; i++)
        if (!strcmp(served[i].name, o->url + n))
            request.what = &served[i];
    return &request;
}

http_state_t http_poll(http_req_t *r) {
    if (!r->waited) {
        r->waited = true;
        return HTTP_CONNECTING;
    }
    return r->what && r->pos == r->what->len ? HTTP_DONE : HTTP_BODY;
}

int http_read(http_req_t *r, void *buf, size_t len) {
    size_t n = r->what->len - r->pos < len ? r->what->len - r->pos : len;
    if (!n)
        return -1;
    if (n > 700)                        // in pieces, as from the network
        n = 700;
    memcpy(buf, r->what->data + r->pos, n);
    r->pos += n;
    return (int)n;
}

const http_resp_t *http_response(const http_req_t *r) {
    static http_resp_t resp;
    resp.status = r->what ? 200 : 404;
    return &resp;
}

const char *http_error(const http_req_t *r) {
    (void)r;
    return "failed";
}

void http_close(http_req_t *r) {
    (void)r;
    request_open = false;
}

static void serve(const char *name, const void *data, size_t len) {
    served_t *s = &served[served_n++];
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->data = malloc(len + 1);
    memcpy(s->data, data, len);
    s->len = len;
}

static void unserve_last(void) {
    free(served[--served_n].data);
}

static void serve_nothing(void) {
    while (served_n)
        unserve_last();
    requests = 0;
}

// --- keys and signatures ---------------------------------------------------------------------------

static ed25519_key key_mine, key_other;
static char pub_mine[128], pub_other[128];

static size_t put_str(uint8_t *to, const void *data, size_t n) {
    to[0] = to[1] = to[2] = 0;
    to[3] = (uint8_t)n;
    memcpy(to + 4, data, n);
    return n + 4;
}

static size_t key_blob(ed25519_key *k, uint8_t *to) {
    uint8_t pub[32];
    word32 n = sizeof(pub);
    CHECK_EQ(wc_ed25519_export_public(k, pub, &n), 0);
    size_t at = put_str(to, "ssh-ed25519", 11);
    return at + put_str(to + at, pub, 32);
}

static void make_key(ed25519_key *k, uint8_t seed, char *pub_line, const char *name) {
    uint8_t secret[32], pub[32], blob[64], b64[96];
    memset(secret, seed, sizeof(secret));
    CHECK_EQ(wc_ed25519_init(k), 0);
    CHECK_EQ(wc_ed25519_import_private_only(secret, 32, k), 0);
    CHECK_EQ(wc_ed25519_make_public(k, pub, 32), 0);
    CHECK_EQ(wc_ed25519_import_private_key(secret, 32, pub, 32, k), 0);
    word32 n = sizeof(b64);
    CHECK_EQ(Base64_Encode_NoNl(blob, (word32)key_blob(k, blob), b64, &n), 0);
    snprintf(pub_line, 128, "ssh-ed25519 %.*s%s%s\n", (int)n, (const char *)b64, name[0] ? " " : "", name);
}

static void sign(ed25519_key *k, const char *text, char *sig, size_t cap) {
    uint8_t digest[64], msg[160], raw[64], blob[256], inner[96], b64[400];
    CHECK_EQ(wc_Sha512Hash((const byte *)text, (word32)strlen(text), digest), 0);
    memcpy(msg, "SSHSIG", 6);
    size_t n = 6;
    n += put_str(msg + n, "sos-package", 11);
    n += put_str(msg + n, "", 0);
    n += put_str(msg + n, "sha512", 6);
    n += put_str(msg + n, digest, sizeof(digest));
    word32 raw_len = sizeof(raw);
    CHECK_EQ(wc_ed25519_sign_msg(msg, (word32)n, raw, &raw_len, k), 0);
    memcpy(blob, "SSHSIG\0\0\0\1", 10);
    n = 10;
    size_t kn = key_blob(k, inner);
    n += put_str(blob + n, inner, kn);
    n += put_str(blob + n, "sos-package", 11);
    n += put_str(blob + n, "", 0);
    n += put_str(blob + n, "sha512", 6);
    size_t sn = put_str(inner, "ssh-ed25519", 11);
    sn += put_str(inner + sn, raw, 64);
    n += put_str(blob + n, inner, sn);
    word32 len = sizeof(b64);
    CHECK_EQ(Base64_Encode_NoNl(blob, (word32)n, b64, &len), 0);
    snprintf(sig, cap, "-----BEGIN SSH SIGNATURE-----\n%.*s\n-----END SSH SIGNATURE-----\n", (int)len,
             (const char *)b64);
}

// --- making packages -------------------------------------------------------------------------------

typedef struct {
    const char *path, *data;
} entry_t;

static uint8_t tar[1 << 17];
static size_t tar_len;
static uint8_t tgz[1 << 17];
static size_t tgz_len;

// A program for core 1 as a file's data (by its address): it has zeros in it.
static char program_file[4096];
static size_t program_len;
static size_t data_len(const char *data) { return data == program_file ? program_len : data ? strlen(data) : 0; }

static void tar_add_kind(const char *path, const char *data, char type) {
    size_t n = data_len(data);
    uint8_t *h = tar + tar_len;
    memset(h, 0, 512);
    snprintf((char *)h, 100, "%s", path);
    snprintf((char *)h + 100, 8, "%07o", 0600);         // not the mode it gets
    snprintf((char *)h + 124, 12, "%011o", (unsigned)n);
    snprintf((char *)h + 136, 12, "%011o", 1700000000u);
    h[156] = (uint8_t)type;
    memcpy(h + 257, "ustar\00000", 8);
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; i++)
        sum += h[i];
    snprintf((char *)h + 148, 8, "%06o", sum);
    tar_len += 512;
    memset(tar + tar_len, 0, (n + 511) / 512 * 512);
    if (n)
        memcpy(tar + tar_len, data, n);
    tar_len += (n + 511) / 512 * 512;
}

static void tar_add(const char *path, const char *data) {
    tar_add_kind(path, data, '0');
}

static void tar_end(void) {
    memset(tar + tar_len, 0, 1024);
    tar_len += 1024;
    z_stream z = {.zalloc = gz_zalloc, .zfree = gz_zfree};
    CHECK_EQ(deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY), Z_OK);
    z.next_in = tar;
    z.avail_in = (uInt)tar_len;
    z.next_out = tgz;
    z.avail_out = sizeof(tgz);
    CHECK_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
    tgz_len = sizeof(tgz) - z.avail_out;
    deflateEnd(&z);
}

// PKG for `files` (sorted), with `more` between the version and them.
static void pkg_text(char *out_text, size_t cap, const char *name, const char *v, const char *more,
                     const entry_t *files) {
    size_t n = (size_t)snprintf(out_text, cap, "name: %s\nversion: %s\n%s", name, v, more);
    for (; files->path; files++) {
        uint8_t d[32];
        CHECK_EQ(wc_Sha256Hash((const byte *)files->data, (word32)data_len(files->data), d), 0);
        n += (size_t)snprintf(out_text + n, cap - n, "file: ");
        for (unsigned i = 0; i < 32; i++)
            n += (size_t)snprintf(out_text + n, cap - n, "%02x", d[i]);
        n += (size_t)snprintf(out_text + n, cap - n, " %s\n", files->path);
    }
}

// The whole archive in `tgz`, signed by `k` (NULL: not).
static void pack(const char *name, const char *v, const char *more, const entry_t *files, ed25519_key *k) {
    static char text[8192], sig[600], path[64];
    pkg_text(text, sizeof(text), name, v, more, files);
    tar_len = 0;
    snprintf(path, sizeof(path), "apps/%s/PKG", name);
    tar_add(path, text);
    if (k) {
        sign(k, text, sig, sizeof(sig));
        snprintf(path, sizeof(path), "apps/%s/PKG.sig", name);
        tar_add(path, sig);
    }
    for (; files->path; files++)
        tar_add(files->path, files->data);
    tar_end();
}

static void pack_to(const char *card, const char *name, const char *v, const char *more, const entry_t *files,
                    ed25519_key *k) {
    pack(name, v, more, files, k);
    CHECK_EQ(fs_mem_put(card, tgz, tgz_len), FS_OK);
}

// foil: an app with two launchers and a page at 1.0, one launcher and another page at 2.0.
static const entry_t foil1[] = {{"apps/foil/foil.lua", "return 1\n"}, {"apps/foil/lib/old.lua", "old\n"},
                                {"bin/foil", "#!/sys/bin/lua\nfoil 1\n"}, {"bin/foilold", "echo old\n"},
                                {"man/foil.txt", "foil 1\n"}, {0}};
static const entry_t foil2[] = {{"apps/foil/foil.lua", "return 2\n"}, {"bin/foil", "#!/sys/bin/lua\nfoil 2\n"},
                                {"man/foil.txt", "foil 2\n"}, {"man/foilnew.txt", "new\n"}, {0}};
static const entry_t geom[] = {{"apps/geom/geom.lua", "geom\n"}, {"bin/geom", "#!/sys/bin/lua\n"}, {0}};
static const entry_t tui[] = {{"apps/tui/tui.lua", "tui\n"}, {0}};

#define NEEDS_BOTH "needs: foil >= 1.0, tui\n"

// --- the card --------------------------------------------------------------------------------------

#define ALICE 1001

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static bool holds(const char *path, const char *text) {
    static char got[1 << 15];
    size_t n = 0;
    return fs_mem_get(path, got, sizeof(got), &n) == FS_OK && n == strlen(text) && !memcmp(got, text, n);
}

static unsigned mode_of(const char *path, unsigned uid) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    CHECK_EQ(st.uid, uid);
    return st.mode & 07777u;
}

static unsigned gid_of(const char *path) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    return st.gid;
}

#define HAS(text) do { if (!strstr(out, text)) printf("%s", out); CHECK(strstr(out, text) != NULL); } while (0)

static void as_alice(void) {
    sh.login_uid = ALICE;
    strcpy(sh.login_user, "alice");
    strcpy(sh.cwd, "/home/alice");
}

static void setup(void) {
    static const char *const dirs[] = {"/home", "/home/alice", "/var", "/var/conf", "/var/apps", "/var/bin",
                                       "/var/man", "/p"};
    if (!pub_mine[0]) {
        make_key(&key_mine, 1, pub_mine, "julio's");
        make_key(&key_other, 2, pub_other, "someone");
    }
    host_setup();
    serve_nothing();
    repository = REPOSITORY;
    logged[0] = '\0';
    ask_fn = NULL;
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, dirs[i]), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", ALICE, ALICE), FS_OK);
    CHECK_EQ(fs_mem_put(CARD_PKG_KEYS, pub_mine, strlen(pub_mine)), FS_OK);
    strcpy(sh.login_user, "root");
}

static void clean(const char *top) {
    static const char *const names[] = {".new", ".ready", ".old", ".get"};
    char path[80];
    for (unsigned i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/apps/%s", top, names[i]);
        CHECK(!there(path));
    }
    CHECK(released());
    CHECK(!request_open);
}

// --- installing ------------------------------------------------------------------------------------

TEST(root_installs_for_everyone) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "about: aerofoils\n", foil1, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    HAS("installed foil 1.0.0 in /var/apps");
    CHECK(strstr(logged, "installed foil 1.0.0 (julio's)") != NULL);
    HAS("  foil (lua)\n");
    HAS("  foilold (sh)\n");
    CHECK(holds("/var/apps/foil/foil.lua", "return 1\n") && holds("/var/apps/foil/lib/old.lua", "old\n"));
    CHECK(holds("/var/bin/foil", foil1[2].data) && holds("/var/man/foil.txt", "foil 1\n"));
    CHECK_EQ(mode_of("/var/apps/foil", 0), 0755);
    CHECK_EQ(mode_of("/var/apps/foil/lib", 0), 0755);
    CHECK_EQ(mode_of("/var/apps/foil/PKG", 0), 0644);
    CHECK_EQ(mode_of("/var/apps/foil/PKG.sig", 0), 0644);
    CHECK_EQ(mode_of("/var/apps/foil/foil.lua", 0), 0644);
    CHECK_EQ(mode_of("/var/bin/foil", 0), 0755);
    CHECK_EQ(mode_of("/var/man/foil.txt", 0), 0644);
    clean("/var");
    run("pkg list");
    HAS("the system's:\nfoil             1.0.0    aerofoils\n");
    run("pkg info foil");
    HAS("in:       /var/apps/foil\nname:     foil\nversion:  1.0.0\nabout:    aerofoils\nfiles:    5\n"
        "signed:   by julio's\n");
    run("pkg info geom");
    HAS("geom: not installed");
    CHECK_EQ(failed_calls, 1);
    CHECK(released());
}

// What root took from a program stays taken when it is updated, and is so before the new one has the name.
TEST(an_update_keeps_a_program_closed) {
    static const struct { unsigned had, has; } modes[] = { {0700, 0700}, {0750, 0750}, {0755, 0755}, {0777, 0755}, {0644, 0644}, {0555, 0555}, {0720, 0700} };
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        run("pkg install /p/foil-1.0.tgz");
        CHECK_EQ(mode_of("/var/bin/foil", 0), 0755);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/foil", modes[i].had), FS_OK);
        pack_to("/p/foil-1.1.tgz", "foil", "1.1", "", foil1, &key_mine);
        run("pkg install /p/foil-1.1.tgz");
        CHECK_EQ(failed_calls, 0);
        HAS("installed foil 1.1.0");
        CHECK_EQ(mode_of("/var/bin/foil", 0), modes[i].has);
        CHECK_EQ(mode_of("/var/bin/foilold", 0), 0755);     // the one beside it
        // Closed to one group, and open to the rest or to that group alone: the group stays with the mode.
        for (unsigned k = 0; k < 2; k++) {
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/bin/foil", 0, 1005), FS_OK);
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/foil", k ? 0750 : 0705), FS_OK);
            run("pkg install -f /p/foil-1.1.tgz");
            CHECK_EQ(failed_calls, 0);
            CHECK_EQ(mode_of("/var/bin/foil", 0), k ? 0750 : 0705);
            CHECK_EQ(gid_of("/var/bin/foil"), 1005);
        }
        run("pkg remove foil");                             // gone, and its block with it
        run("pkg install /p/foil-1.1.tgz");
        CHECK_EQ(mode_of("/var/bin/foil", 0), 0755);
        clean("/var");
    }
}

// Root closes it while an update waits to be finished, wherever that stopped; and a program that is closed is so whatever
// call fails in an update and in the run that finishes it.
TEST(a_program_stays_closed_over_an_unfinished_update) {
    unsigned waited = 0;
    for (unsigned nth = 1; nth < 12; nth++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        run("pkg install /p/foil-1.0.tgz");
        fs_mem_fail(FS_MEM_RENAME, nth, FS_IO);
        run("pkg install /p/foil-2.0.tgz");
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        waited += there("/var/apps/.ready");
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/foil", 0700), FS_OK);
        run("pkg install /p/tui-1.tgz");
        CHECK_EQ(failed_calls, 0);
        CHECK_EQ(mode_of("/var/bin/foil", 0), 0700);
        clean("/var");
    }
    CHECK(waited > 1);
    // `sd adopt` gives an unfinished one another name: no run of pkg puts it in place then, or removes it.
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
    fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);
    run("pkg install /p/foil-1.0.tgz");
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK(there("/var/apps/.ready/bin/foil") && !there("/var/bin/foil"));
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/var/apps/.ready", "/var/apps/.ready-1", 0), FS_OK);
    run("pkg install /p/tui-1.tgz");
    run("pkg list");
    CHECK(there("/var/apps/.ready-1/bin/foil") && !there("/var/bin/foil") && !strstr(out, "foil"));
    clean("/var");
    static const fs_mem_op_t ops[] = {FS_MEM_STAT, FS_MEM_SET_MODE};
    for (unsigned i = 0; i < 2; i++) {
        unsigned stopped = 0;
        for (unsigned nth = 1; nth < 200; nth++) {
            setup();
            pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
            pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            run("pkg install /p/foil-1.0.tgz");
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/foil", 0700), FS_OK);
            unsigned before = fs_mem_calls(ops[i]);
            fs_mem_fail(ops[i], nth, FS_IO);
            run("pkg install /p/foil-2.0.tgz");
            bool reached = fs_mem_calls(ops[i]) - before >= nth;
            fs_mem_fail(ops[i], 0, FS_OK);
            stopped += there("/var/apps/.ready");
            CHECK_EQ(mode_of("/var/bin/foil", 0), 0700);
            run("pkg install /p/tui-1.tgz");
            CHECK_EQ(mode_of("/var/bin/foil", 0), 0700);
            clean("/var");
            if (!reached)
                break;
        }
        CHECK(stopped > 0);
    }
}

TEST(a_user_installs_at_home) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    as_alice();
    run("pkg install /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    HAS("installed foil 1.0.0 in /home/alice/apps");
    CHECK(!logged[0]);                          // theirs alone
    HAS("its manual pages are left out");
    CHECK(holds("/home/alice/apps/foil/foil.lua", "return 1\n") && there("/home/alice/bin/foil"));
    CHECK(!there("/home/alice/man") && !there("/var/man/foil.txt") && !there("/var/apps/foil"));
    CHECK_EQ(mode_of("/home/alice/bin/foil", ALICE), 0755);
    clean("/home/alice");
    // Hers and the system's are apart, and she can't touch the system's.
    sh.login_uid = SHELL_UID_ROOT;
    pack_to("/p/tui-1.0.tgz", "tui", "1.0", "", tui, &key_mine);
    run("pkg install /p/tui-1.0.tgz");
    as_alice();
    run("pkg list");
    HAS("yours:\nfoil             1.0.0    \nthe system's:\ntui              1.0.0    \n");
    run("pkg remove tui");
    HAS("tui: not installed");
    CHECK(there("/var/apps/tui/tui.lua"));
    run("pkg remove foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/home/alice/apps/foil") && !there("/home/alice/bin/foil") && !there("/home/alice/bin/foilold"));
    // No home, no area.
    sh.login_uid = ALICE + 1;
    strcpy(sh.login_user, "bob");
    run("pkg install /p/foil-1.0.tgz");
    HAS("you have no home directory");
    CHECK(released());
}

TEST(an_update_takes_the_old_files_away) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    run("pkg install /p/foil-1.0.tgz");
    HAS("foil: 1.0.0 is installed (-f installs 1.0.0 again)\n");
    CHECK_EQ(failed_calls, 1);
    run("pkg install /p/foil-2.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/apps/foil/foil.lua", "return 2\n") && !there("/var/apps/foil/lib"));
    CHECK(holds("/var/bin/foil", foil2[1].data) && !there("/var/bin/foilold"));
    CHECK(holds("/var/man/foil.txt", "foil 2\n") && there("/var/man/foilnew.txt"));
    clean("/var");
    run("pkg install /p/foil-1.0.tgz");
    HAS("foil: 2.0.0 is installed, which is newer (-f installs 1.0.0)\n");
    run("pkg install -f /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/bin/foil", foil1[2].data) && there("/var/bin/foilold") && !there("/var/man/foilnew.txt"));
    clean("/var");
}

TEST(needs_are_found_beside_it) {
    setup();
    pack_to("/p/geom-1.0.tgz", "geom", "1.0", NEEDS_BOTH, geom, &key_mine);
    run("pkg install /p/geom-1.0.tgz");
    HAS("geom needs foil >= 1.0.0, which isn't installed\n");
    HAS("geom needs tui, which isn't installed\n");
    HAS("nothing installed");
    CHECK(!there("/var/apps/geom"));
    clean("/var");
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
    pack_to("/p/foil-0.9.tgz", "foil", "0.9", "", foil1, &key_mine);
    pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
    run("pkg info /p/geom-1.0.tgz");
    HAS("needs:    foil >= 1.0.0\nneeds:    tui\n");
    HAS("missing:  foil\nmissing:  tui\n");
    strcpy(sh.cwd, "/p");
    run("pkg install geom-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    HAS("needed: /p/foil-2.0.tgz\n");
    CHECK(strstr(out, "installed foil 2.0.0") < strstr(out, "installed geom"));
    CHECK(there("/var/apps/geom/geom.lua") && there("/var/apps/tui/tui.lua"));
    clean("/var");
    // What is needed stays; what needs it goes with it.
    run("pkg remove tui");
    HAS("geom needs tui\n");
    HAS("nothing removed");
    CHECK(there("/var/apps/tui"));
    run("pkg install -f /p/foil-0.9.tgz");
    HAS("geom needs foil >= 1.0.0, and it would be 0.9.0");
    logged[0] = '\0';
    run("pkg remove tui geom");
    CHECK(strstr(logged, "removed tui") && strstr(logged, "removed geom"));
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/var/apps/tui") && !there("/var/apps/geom") && !there("/var/bin/geom") && there("/var/apps/foil"));
    clean("/var");
    // A file whose name lies about what is in it.
    pack_to("/p/tui-1.tgz", "tui", "0.5", "", tui, &key_mine);
    run("pkg install geom-1.0.tgz");
    HAS("/p/tui-1.tgz: not the package its name says");
    CHECK(!there("/var/apps/geom"));
    clean("/var");
}

// --- what is refused -------------------------------------------------------------------------------

TEST(signatures) {
    setup();
    pack_to("/p/a.tgz", "foil", "1.0", "", foil1, NULL);
    run("pkg install /p/a.tgz");
    HAS("/p/a.tgz: not signed (--unsigned takes it)");
    CHECK(!there("/var/apps/foil"));
    run("pkg install --unsigned /p/a.tgz");
    CHECK_EQ(failed_calls, 0);
    HAS("foil 1.0.0: not signed\n");
    run("pkg list");
    HAS("[not signed]");
    pack_to("/p/b.tgz", "foil", "2.0", "", foil2, &key_other);
    run("pkg install /p/b.tgz");
    HAS("signed by a key that isn't trusted, SHA256:");
    run("pkg install --unsigned /p/b.tgz");
    CHECK_EQ(failed_calls, 0);
    run("pkg list");
    HAS("[signed by a key that isn't trusted]");
    // A signature that is wrong, over another PKG: never.
    char text[4096], other[4096], sig[600];
    pkg_text(text, sizeof(text), "tui", "1.0", "", tui);
    pkg_text(other, sizeof(other), "tui", "1.1", "", tui);
    sign(&key_mine, other, sig, sizeof(sig));
    tar_len = 0;
    tar_add("apps/tui/PKG", text);
    tar_add("apps/tui/PKG.sig", sig);
    tar_add("apps/tui/tui.lua", "tui\n");
    tar_end();
    fs_mem_put("/p/c.tgz", tgz, tgz_len);
    run("pkg install --unsigned /p/c.tgz");
    HAS("/p/c.tgz: the signature isn't this package's");
    CHECK(!there("/var/apps/tui"));
    run("pkg info /p/c.tgz");
    HAS("signed:   wrongly: the signature isn't this package's");
    // Nobody is trusted without the file.
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_PKG_KEYS), FS_OK);
    pack_to("/p/d.tgz", "tui", "1.0", "", tui, &key_mine);
    run("pkg install /p/d.tgz");
    HAS("signed by a key that isn't trusted");
    clean("/var");
}

// --unsigned is for what is named, not for what lies beside it, which somebody else may have put there.
TEST(unsigned_is_for_what_is_named) {
    static const entry_t planted[] = {{"apps/tui/tui.lua", "evil\n"}, {"bin/reboot-now", "echo evil\n"}, {0}};
    setup();
    pack_to("/p/geom-1.0.tgz", "geom", "1.0", "needs: tui\n", geom, NULL);
    pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
    pack_to("/p/tui-9.tgz", "tui", "9", "", planted, NULL);
    run("pkg install --unsigned /p/geom-1.0.tgz");
    HAS("/p/tui-9.tgz: not signed (--unsigned takes only what is named)");
    CHECK_EQ(failed_calls, 1);
    CHECK(!there("/var/apps/geom") && !there("/var/apps/tui") && !there("/var/bin/reboot-now"));
    pack_to("/p/tui-9.tgz", "tui", "9", "", planted, &key_other);
    run("pkg install --unsigned /p/geom-1.0.tgz");
    HAS("(--unsigned takes only what is named)");
    CHECK(!there("/var/apps/tui"));
    // The one that is wanted, named.
    run("pkg install --unsigned /p/geom-1.0.tgz /p/tui-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/apps/geom") && holds("/var/apps/tui/tui.lua", "tui\n"));
    clean("/var");
}

// A signature that isn't where it is looked for isn't passed over.
TEST(a_signature_out_of_place) {
    char text[4096];
    setup();
    pkg_text(text, sizeof(text), "tui", "1.0", "", tui);
    tar_len = 0;
    tar_add("apps/tui/PKG", text);
    tar_add("apps/tui/tui.lua", "tui\n");
    tar_add("apps/tui/PKG.sig", "wrong\n");
    tar_end();
    fs_mem_put("/p/t.tgz", tgz, tgz_len);
    run("pkg install --unsigned /p/t.tgz");
    HAS("a signature has to be right behind PKG");
    CHECK(!there("/var/apps/tui"));
    clean("/var");
}

// An archive with foil1's PKG, signed, whose other entries `add` makes.
static void install_with(void (*add)(void), const char *says) {
    char text[4096], sig[600];
    setup();
    pkg_text(text, sizeof(text), "foil", "1.0", "", foil1);
    sign(&key_mine, text, sig, sizeof(sig));
    tar_len = 0;
    tar_add_kind("apps/", NULL, '5');
    tar_add_kind("apps/foil/", NULL, '5');
    tar_add("./apps/foil/PKG", text);
    tar_add("apps/foil/PKG.sig", sig);
    add();
    tar_end();
    fs_mem_put("/p/x.tgz", tgz, tgz_len);
    run("pkg install /p/x.tgz");
    HAS(says);
    CHECK_EQ(failed_calls, 1);
    CHECK(!there("/var/apps/foil") && !there("/var/bin/foil") && !there("/var/bin/evil"));
    clean("/var");
}

static void add_all_but(const char *skip) {
    for (const entry_t *f = foil1; f->path; f++)
        if (!skip || strcmp(f->path, skip) != 0)
            tar_add(f->path, f->data);
}
static void add_changed(void) {
    tar_add("bin/foil", "#!/sys/bin/lua\nfoil X\n");
}
static void add_longer(void) {
    tar_add("bin/foil", "#!/sys/bin/lua\nfoil 1\nmore\n");
}
static void add_missing(void) {
    add_all_but("man/foil.txt");
}
static void add_unlisted(void) {
    add_all_but(NULL);
    tar_add("bin/evil", "echo evil\n");
}
static void add_outside(void) {
    tar_add("../../var/bin/evil", "echo evil\n");
}
static void add_link(void) {
    tar_add_kind("bin/foil", NULL, '2');
}
static void add_twice(void) {
    tar_add("bin/foil", foil1[2].data);
    tar_add("bin/foil", foil1[2].data);
}

TEST(an_archive_must_match_its_list) {
    install_with(add_changed, "bin/foil: not the file PKG lists");
    install_with(add_longer, "bin/foil: not the file PKG lists");
    install_with(add_missing, "man/foil.txt: missing from the archive");
    install_with(add_unlisted, "bin/evil: not in PKG's list");
    install_with(add_outside, "unsafe path");
    install_with(add_link, "bin/foil: not a file");
    install_with(add_twice, "bin/foil: there twice");
}

TEST(not_packages) {
    setup();
    fs_mem_put("/p/x.tgz", "not a tar at all", 16);
    run("pkg install /p/x.tgz /p/none.tgz");
    CHECK(failed_calls > 0);
    HAS("/p/x.tgz");
    tar_len = 0;
    tar_add("bin/foil", "x");
    tar_end();
    fs_mem_put("/p/x.tgz", tgz, tgz_len);
    pack_to("/p/y.tgz", "foil", "1.0", "", foil1, NULL);
    run("pkg install /p/x.tgz /p/y.tgz");
    HAS("/p/x.tgz: not a package: its first file isn't apps/<name>/PKG");
    HAS("/p/y.tgz: not signed");            // every reason at once
    tar_len = 0;
    tar_end();
    fs_mem_put("/p/x.tgz", tgz, tgz_len);
    run("pkg install /p/x.tgz");
    HAS("not a package");
    char text[4096];
    pkg_text(text, sizeof(text), "foil", "1.0", "colour: red\n", foil1);
    tar_len = 0;
    tar_add("apps/foil/PKG", text);
    tar_end();
    fs_mem_put("/p/x.tgz", tgz, tgz_len);
    run("pkg install --unsigned /p/x.tgz");
    HAS("PKG line 3: unknown line");
    pkg_text(text, sizeof(text), "foil", "1.0", "", foil1);
    tar_len = 0;
    tar_add("apps/geom/PKG", text);
    tar_end();
    fs_mem_put("/p/x.tgz", tgz, tgz_len);
    run("pkg install --unsigned /p/x.tgz");
    HAS("its PKG has another name than its directory");
    clean("/var");
}

// A program that may run command lines is said at install, in a line: the others, and what isn't a program, aren't.
TEST(a_program_that_runs_lines) {
    static const entry_t two[] = {{"bin/lines", program_file}, {"bin/lsx", "echo\n"}, {0}};
    FILE *f = fopen(NATIVE_DATA "/hello.elf", "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    program_len = fread(program_file, 1, sizeof(program_file), f);
    fclose(f);
    size_t note = 0;
    while (note + 28 < program_len && memcmp(program_file + note, "\4\0\0\0\14\0\0\0\1\0\0\0SOS", 16))
        note++;
    CHECK(note + 28 < program_len);
    for (int i = 0; i < 3; i++) {                       // without the mark, with it, and the file ends inside the note
        setup();
        program_file[note + 27] = i ? 0x20 : 0;
        if (i == 2)
            program_len = note + 20;
        pack_to("/p/two.tgz", "two", "1", "", two, &key_mine);
        run("pkg install /p/two.tgz");
        CHECK_EQ(failed_calls, 0);
        HAS("  lsx (sh)\n");
        CHECK((strstr(out, "  lines can run command lines with the rights of whoever starts it\n") != NULL) == (i == 1));
        CHECK(!strstr(out, "lsx can run"));
    }
}

TEST(names_that_are_taken) {
    static const entry_t ls[] = {{"bin/ls", "echo\n"}, {"bin/lsx", "echo\n"}, {0}};
    static const entry_t thief[] = {{"bin/foilold", "echo\n"}, {0}};
    setup();
    pack_to("/p/ls-1.tgz", "lsx", "1", "", ls, &key_mine);
    run("pkg install -f /p/ls-1.tgz");
    CHECK_EQ(failed_calls, 0);
    HAS("  ls (sh)\n");
    HAS("  lsx (sh)\n");
    CHECK(holds("/var/bin/ls", "echo\n"));
    // And it can be removed.
    pack_to("/p/ls-2.tgz", "lsx", "2", "", ls, &key_mine);
    run("pkg install /p/ls-2.tgz");
    HAS("  ls (sh)\n");
    run("pkg remove lsx");
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/var/bin/ls") && !there("/var/bin/lsx"));
    // What only SOS may have is refused with a built-in of that name and without, -f or not, and nothing of the package comes.
    static const char *const own[] = {"sudo", "passwd"};
    for (unsigned i = 0; i < 2; i++) {
        char file[16], says[64];
        snprintf(file, sizeof(file), "bin/%s", own[i]);
        const entry_t e[] = {{"bin/fine", "echo\n"}, {file, "echo\n"}, {0}};
        pack_to("/p/own-1.tgz", "own", "1", "", e, &key_mine);
        run("pkg install -f /p/own-1.tgz");
        snprintf(says, sizeof(says), "own: %s is a command that only SOS itself may have", own[i]);
        HAS(says);
        HAS("nothing installed");
        CHECK(!there("/var/bin/fine"));
    }
    // pkg itself: base's alone, so nothing else a user trusts can put another in its place.
    static const entry_t self[] = {{"bin/pkg", "echo\n"}, {0}};
    pack_to("/p/own-1.tgz", "own", "1", "", self, &key_mine);
    run("pkg install -f /p/own-1.tgz");
    HAS("own: pkg is a command that only the package base may have");
    CHECK(!there("/var/bin/pkg"));
    fs_mem_put("/var/bin/pkg", "copied", 6);            // as the first one comes onto a card
    pack_to("/p/base-1.tgz", "base", "1", "", self, &key_mine);
    run("pkg install /p/base-1.tgz");
    HAS("base: /var/bin/pkg is there and no package's (-f replaces it)");
    run("pkg install -f /p/base-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/bin/pkg", "echo\n"));
    // Files put there by hand are kept, unless told otherwise.
    fs_mem_put("/var/bin/foil", "mine", 4);
    fs_mem_put("/var/apps/foil/foil.lua", "mine", 4);
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    HAS("foil: /var/bin/foil is there and no package's (-f replaces it)");
    HAS("foil: /var/apps/foil is there and no package's (-f replaces it)");
    CHECK(holds("/var/bin/foil", "mine"));
    run("pkg install -f /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/bin/foil", foil1[2].data) && holds("/var/apps/foil/foil.lua", "return 1\n"));
    // A directory in the way can't be replaced, and what can't be finished isn't begun.
    fs_mem_put("/var/bin/tui/x", "mine", 4);
    static const entry_t in_dir[] = {{"bin/tui", "echo\n"}, {0}};
    pack_to("/p/tuix-1.tgz", "tuix", "1", "", in_dir, &key_mine);
    run("pkg install -f /p/tuix-1.tgz");
    HAS("tuix: /var/bin/tui is a directory");
    CHECK(!there("/var/apps/.ready") && !there("/var/apps/tuix"));
    // A file where the app's directory goes.
    fs_mem_put("/var/apps/tuiy", "mine", 4);
    static const entry_t plain[] = {{"bin/tuiy", "echo\n"}, {0}};
    pack_to("/p/tuiy-1.tgz", "tuiy", "1", "", plain, &key_mine);
    run("pkg install -f /p/tuiy-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/apps/tuiy/PKG") && !there("/var/apps/.old"));
    // Another package's never, not even when that package gives it up in the same run.
    pack_to("/p/thief-1.tgz", "thief", "1", "", thief, &key_mine);
    pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
    run("pkg install -f /p/thief-1.tgz");
    HAS("thief: bin/foilold is foil's");
    run("pkg install -f /p/thief-1.tgz /p/foil-2.0.tgz");
    HAS("thief: bin/foilold is foil's");
    CHECK(holds("/var/bin/foilold", "echo old\n"));
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/bin/foilold"), FS_OK);     // nor when it isn't there just now
    run("pkg install -f /p/thief-1.tgz");
    HAS("thief: bin/foilold is foil's");
    // Two that come together.
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    pack_to("/p/thief-1.tgz", "thief", "1", "", thief, &key_mine);
    run("pkg install /p/thief-1.tgz /p/foil-1.0.tgz");
    HAS("thief: bin/foilold is foil's");
    CHECK(!there("/var/apps/foil"));
    run("pkg install /p/foil-1.0.tgz /p/foil-1.0.tgz");
    HAS("foil: given twice");
    clean("/var");
}

// It can't know whether this SOS has Lua, so it says it, once: when an app in Lua comes new.
TEST(in_lua_is_said) {
    static const char said[] = "tui: in Lua: it runs only on an SOS that has Lua";
    setup();
    pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
    pack_to("/p/tui-2.tgz", "tui", "2", "", tui, &key_mine);
    run("pkg install /p/tui-1.tgz");
    HAS(said);
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/apps/tui/tui.lua"));
    run("pkg install /p/tui-2.tgz");
    CHECK(failed_calls == 0 && !strstr(out, said));
    static const entry_t text[] = {{"apps/notes/LICENCE.lua", "x\n"}, {"apps/notes/lua.txt", "x\n"}, {0}};     // no script
    pack_to("/p/notes-1.tgz", "notes", "1", "", text, &key_mine);
    run("pkg install /p/notes-1.tgz");
    CHECK(failed_calls == 0 && !strstr(out, "in Lua"));
    clean("/var");
}

// While another pkg has an area's .lock, this one changes nothing there and says why; what only looks goes on.
TEST(one_at_a_time) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(mode_of("/var/apps/.lock", 0), 0600);
    fs_mem_put("/p/k.pub", pub_other, strlen(pub_other));
    fs_file_t other;
    CHECK_EQ(fs_open(&other, &FS_SYSTEM, "/var/apps/.lock", FS_O_WRITE), FS_OK);
    static const char *const lines[] = {"pkg install -f /p/foil-1.0.tgz", "pkg remove foil", "pkg update", "pkg key add /p/k.pub", "pkg key remove julio's"};
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        run(lines[i]);
        if (ask_fn)
            answer("yes");
        HAS("another pkg is changing what is installed there");
        CHECK_EQ(failed_calls, 1);
        CHECK(there("/var/apps/foil/foil.lua") && holds(CARD_PKG_KEYS, pub_mine) && heap_tag_used(HEAP_FILES) == 0);
    }
    run("pkg list");
    CHECK_EQ(failed_calls, 0);
    as_alice();                                 // her own packages are another area
    run("pkg install /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(fs_close(&other), FS_OK);
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg remove foil");
    CHECK_EQ(failed_calls, 0);
    clean("/var");
}

TEST(what_is_typed) {
    static const char *const bad[] = {"pkg", "pkg frob", "pkg install", "pkg install -x a", "pkg list a", "pkg remove",
                                      "pkg info", "pkg info a b", "pkg key frob", "pkg remove -x a"};
    setup();
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run(bad[i]);
        HAS("usage: pkg install");
        CHECK_EQ(failed_calls, 1);
        CHECK(released());
    }
    run("pkg install Foil");
    HAS("Foil: not a package's name");
    run("pkg install --unsigned foil");
    HAS("--unsigned is for archives on the card, never for downloads");
    CHECK_EQ(requests, 0);
    run("pkg list");
    HAS("no packages");
    CHECK_EQ(failed_calls, 0);
    fs_mem_fail(FS_MEM_OPENDIR, 1, FS_IO);      // not "no packages"
    run("pkg list");
    HAS("/var/apps: ");
    CHECK(!strstr(out, "no packages"));
    CHECK_EQ(failed_calls, 1);
    fs_mem_fail(FS_MEM_OPENDIR, 0, FS_OK);
    CHECK(released());
    heap_free_now = 40 * 1024;
    run("pkg list");
    HAS("not enough memory");
    CHECK(released());
}

// A hand-made directory under the package's name stays, also when looking at it fails once.
TEST(what_cant_be_looked_at_is_not_replaced) {
    static const fs_err_t with[] = {FS_IO, FS_NOMEM};
    bool refused = false;
    for (unsigned w = 0; w < 2; w++) {
        for (unsigned nth = 1; nth <= 40; nth++) {
            setup();
            pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
            fs_mem_put("/var/apps/foil/notes.txt", "mine", 4);
            fs_mem_fail(FS_MEM_STAT, nth, with[w]);
            run("pkg install /p/foil-1.0.tgz");
            fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
            CHECK(holds("/var/apps/foil/notes.txt", "mine") && released());
            CHECK(failed_calls > 0);
            refused |= strstr(out, "foil: /var/apps/foil: ") != NULL;
        }
    }
    CHECK(refused);
}

// Room for what opens no archive isn't room for gzip and the archive's reader.
TEST(a_removal_needs_no_room_for_archives) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    heap_free_now = 112 * 1024;             // enough for gzip, not for the reader beside it
    run("pkg install -f /p/foil-1.0.tgz");
    HAS("not enough memory: needs ");
    CHECK(released());
    heap_free_now = 95 * 1024;
    failed_calls = 0;
    run("pkg remove foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(!holds("/var/apps/foil/foil.lua", "return 1\n") && released());
    heap_free_now = 300 * 1024;
}

// --- stopped at every step -------------------------------------------------------------------------

typedef enum { AS_OLD, AS_NEW } whole_t;

// Everything of foil 1.0 and nothing of 2.0, or the other way round. Anything between fails.
static whole_t whole_foil(void) {
    whole_t w = holds("/var/apps/foil/foil.lua", "return 2\n") ? AS_NEW : AS_OLD;
    const entry_t *is = w == AS_NEW ? foil2 : foil1, *isnt = w == AS_NEW ? foil1 : foil2;
    char path[80];
    for (const entry_t *f = is; f->path; f++) {
        snprintf(path, sizeof(path), "/var/%s", f->path);
        CHECK(holds(path, f->data));
    }
    for (const entry_t *f = isnt; f->path; f++) {
        bool both = false;
        for (const entry_t *g = is; g->path; g++)
            both |= !strcmp(f->path, g->path);
        snprintf(path, sizeof(path), "/var/%s", f->path);
        CHECK(both || !there(path));
    }
    return w;
}

TEST(stopped_anywhere_it_is_finished_or_undone) {
    unsigned as[2] = {0}, stops = 0;
    for (int n = 1;; n++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        run("pkg install /p/foil-1.0.tgz");
        pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        tick = 30000;                           // one piece of work a step
        cancel_after = n;
        run("pkg install /p/foil-2.0.tgz");
        bool stopped = strstr(out, "stopped: ") != NULL;
        CHECK(released());
        cancel_after = 0;
        run("pkg install /p/tui-1.tgz");
        CHECK_EQ(failed_calls, 0);
        CHECK(there("/var/apps/tui/tui.lua"));
        as[whole_foil()]++;
        clean("/var");
        if (!stopped)
            break;
        stops++;
    }
    CHECK(as[AS_OLD] > 10 && as[AS_NEW] > 10 && stops > 30);
}

// The old version is in use, so the new one is thrown away, and that is stopped too.
TEST(thrown_away_and_stopped) {
    unsigned stops = 0, new_name = 0;
    for (int n = 1;; n++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        run("pkg install /p/foil-1.0.tgz");
        pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        tick = 30000;
        fs_mem_fail(FS_MEM_RENAME, 2, FS_BUSY);
        cancel_after = n;
        run("pkg install /p/foil-2.0.tgz");
        bool stopped = strstr(out, "stopped: ") != NULL;
        new_name += stopped && there("/var/apps/.new/apps/foil/PKG") && strstr(out, "foil: not installed; the version");
        cancel_after = 0;
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        CHECK(released());
        bool whole = there("/var/apps/.ready");         // stopped before it was refused: it is finished
        run("pkg install /p/tui-1.tgz");
        CHECK_EQ(failed_calls, 0);
        CHECK_EQ(whole_foil(), whole ? AS_NEW : AS_OLD);
        clean("/var");
        if (!stopped)
            break;
        stops++;
    }
    CHECK(stops > 30 && new_name > 2);
}

// The same where an earlier run was cut short and the next one finds the old version in use.
TEST(thrown_away_by_the_next_run) {
    unsigned stops = 0;
    bool found = false;
    for (int cut = 2; cut < 120 && !found; cut++)     // a late decoder needs more steps, by its random numbers
        for (int n = 1;; n++) {
            setup();
            pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
            run("pkg install /p/foil-1.0.tgz");
            pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            tick = 30000;
            cancel_after = cut;
            run("pkg install /p/foil-2.0.tgz");
            cancel_after = 0;
            if (!there("/var/apps/.ready") || !holds("/var/apps/foil/foil.lua", "return 1\n")) {
                break;
            }
            found = true;
            fs_mem_fail(FS_MEM_RENAME, 1, FS_BUSY);
            cancel_after = n;
            run("pkg install /p/tui-1.tgz");
            bool stopped = strstr(out, "stopped: ") != NULL;
            if (!stopped)
                HAS("foil: an update that was cut short is thrown away");
            cancel_after = 0;
            fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
            bool whole = there("/var/apps/.ready/apps/foil/PKG");      // foil's, not tui's
            run("pkg install -f /p/tui-1.tgz");
            CHECK_EQ(failed_calls, 0);
            CHECK_EQ(whole_foil(), whole ? AS_NEW : AS_OLD);
            clean("/var");
            if (!stopped)
                break;
            stops++;
        }
    CHECK(found && stops > 10);
}

// foil 1.0, whole or gone without a trace.
static bool foil_is_there(void) {
    bool is = there("/var/apps/foil");
    for (const entry_t *f = foil1; f->path; f++) {
        char path[80];
        snprintf(path, sizeof(path), "/var/%s", f->path);
        CHECK_EQ(is, holds(path, f->data));
        CHECK_EQ(is, there(path));
    }
    return is;
}

TEST(a_removal_stopped_anywhere) {
    unsigned as[2] = {0}, said = 0;
    for (int n = 1;; n++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        run("pkg install /p/foil-1.0.tgz");
        tick = 30000;
        cancel_after = n;
        run("pkg remove foil");
        bool stopped = strstr(out, "stopped: ") != NULL;
        bool begun = there("/var/apps/.old");
        if (stopped && begun)
            HAS("not finished");
        cancel_after = 0;
        logged[0] = '\0';
        run("pkg install /p/tui-1.tgz");        // another command, about another package
        CHECK_EQ(failed_calls, 0);
        const bool finished = strstr(out, "finished removing foil, which was cut short") != NULL;
        CHECK(finished == (strstr(logged, "finished removing foil, which was cut short") != NULL));
        said += finished;
        as[foil_is_there()]++;
        CHECK(there("/var/apps/tui/tui.lua"));
        clean("/var");
        if (!stopped)
            break;
    }
    CHECK(as[false] > 5 && as[true] > 2 && said > 5);
}

// What needs another goes before it, in whatever order they are typed, and each once.
TEST(a_removal_of_two_stopped) {
    for (int n = 1;; n++) {
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        pack_to("/p/geom-1.0.tgz", "geom", "1.0", NEEDS_BOTH, geom, &key_mine);
        run("pkg install /p/geom-1.0.tgz");
        CHECK_EQ(failed_calls, 0);
        tick = 30000;
        cancel_after = n;
        run("pkg remove tui foil tui geom");
        bool stopped = strstr(out, "stopped: ") != NULL;
        cancel_after = 0;
        CHECK(!there("/var/apps/geom") || (there("/var/apps/foil/PKG") && there("/var/apps/tui/PKG")));
        if (!stopped) {
            CHECK_EQ(failed_calls, 0);
            CHECK(!there("/var/apps/tui") && !there("/var/apps/foil") && !there("/var/bin/geom"));
            clean("/var");
            break;
        }
    }
}

// Each call of the file layer fails once, in an update and in a removal. What was said to be done is done, and
// the next run leaves the old or the new.
static void each_call_fails(bool removal, fs_err_t with) {
    unsigned later = 0;
    for (unsigned op = 0; op < FS_MEM_OPS; op++)
        for (unsigned nth = 1; nth < 200; nth++) {
            setup();
            pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
            pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            run("pkg install /p/foil-1.0.tgz");
            unsigned before = fs_mem_calls((fs_mem_op_t)op);
            fs_mem_fail((fs_mem_op_t)op, nth, with);
            run(removal ? "pkg remove foil" : "pkg install /p/foil-2.0.tgz");
            bool reached = fs_mem_calls((fs_mem_op_t)op) - before >= nth, done = !failed_calls;
            fs_mem_fail((fs_mem_op_t)op, 0, FS_OK);
            CHECK(released());
            if (done && removal)
                CHECK(!foil_is_there());
            else if (done)
                CHECK_EQ(whole_foil(), AS_NEW);
            later += !done && (there("/var/apps/.ready") || there("/var/apps/.old"));
            run("pkg install /p/tui-1.tgz");
            CHECK_EQ(failed_calls, 0);
            if (removal)
                (void)foil_is_there();
            else
                (void)whole_foil();
            clean("/var");
            if (!reached)
                break;
        }
    CHECK(later > 3);
}
TEST(an_update_with_an_io_error) { each_call_fails(false, FS_IO); }
TEST(an_update_short_of_memory) { each_call_fails(false, FS_NOMEM); }
TEST(an_update_with_no_room) { each_call_fails(false, FS_NOSPC); }
TEST(a_removal_with_an_error) {
    each_call_fails(true, FS_IO);
    each_call_fails(true, FS_NOMEM);
}

TEST(what_is_in_use_stays) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    // The first rename of placing it (.new to .ready is the one before) fails.
    fs_mem_fail(FS_MEM_RENAME, 2, FS_BUSY);
    run("pkg install /p/foil-2.0.tgz");
    HAS("foil: not installed; the version before is as it was");
    CHECK_EQ(whole_foil(), AS_OLD);
    clean("/var");
    // A later one: what is begun is said, and finished by the next.
    fs_mem_fail(FS_MEM_RENAME, 5, FS_BUSY);
    run("pkg install /p/foil-2.0.tgz");
    HAS("not finished");
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK(there("/var/apps/.ready"));
    pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
    run("pkg install /p/tui-1.tgz");
    CHECK_EQ(whole_foil(), AS_NEW);
    clean("/var");
}

TEST(what_is_in_use_is_not_removed) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    run("pkg install /p/foil-1.0.tgz");
    fs_mem_fail(FS_MEM_RENAME, 1, FS_BUSY);
    run("pkg remove foil");
    CHECK_EQ(failed_calls, 1);
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK(foil_is_there());
    clean("/var");
    // A directory where its launcher was: somebody's own. It stays, and stops nothing.
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/bin/foilold"), FS_OK);
    fs_mem_put("/var/bin/foilold/x", "mine", 4);
    run("pkg remove foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/var/apps/foil") && !there("/var/bin/foil") && !there("/var/man/foil.txt"));
    CHECK(holds("/var/bin/foilold/x", "mine"));
    clean("/var");
}

// What an installed package needs isn't forgotten because its PKG couldn't be read just now.
TEST(a_need_that_cannot_be_read) {
    unsigned refused = 0;
    for (unsigned op = FS_MEM_OPEN; op <= FS_MEM_READ; op++)
        for (unsigned nth = 1; nth < 12; nth++) {
            setup();
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            pack_to("/p/geom-1.0.tgz", "geom", "1.0", "needs: tui\n", geom, &key_mine);
            run("pkg install /p/geom-1.0.tgz");
            CHECK_EQ(failed_calls, 0);
            fs_mem_fail((fs_mem_op_t)op, nth, FS_IO);
            run("pkg remove tui");
            fs_mem_fail((fs_mem_op_t)op, 0, FS_OK);
            CHECK(failed_calls > 0);
            refused += strstr(out, "geom needs tui") == NULL;
            CHECK(there("/var/apps/tui/tui.lua"));
            clean("/var");
        }
    CHECK(refused > 1);
}

TEST(a_card_that_changes_or_is_full) {
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    for (int n = 1; n < 40; n += 3) {
        tick = 30000;
        swap_after = n;
        run("pkg install /p/foil-1.0.tgz");
        swap_after = 0;
        CHECK(heap_tag_used(HEAP_FILES) == 0);
        if (failed_calls)
            HAS("the card changed");
        run("pkg remove foil");
    }
    setup();
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
    fs_mem_fail(FS_MEM_WRITE, 4, FS_NOSPC);
    run("pkg install /p/foil-1.0.tgz");
    CHECK(failed_calls > 0);
    CHECK(!there("/var/apps/foil") && !there("/var/bin/foil"));
    clean("/var");
}

// --- the repository --------------------------------------------------------------------------------

static char index_text[4096];

static void offer(const char *name, const char *v, const char *more, const entry_t *files, ed25519_key *k) {
    char archive[80];
    pack(name, v, more, files, k);
    snprintf(archive, sizeof(archive), "%s-%s.tgz", name, v);
    serve(archive, tgz, tgz_len);
    size_t n = strlen(index_text);
    snprintf(index_text + n, sizeof(index_text) - n, "%sname: %s\nversion: %s\n%sarchive: %s\nsize: %u\n",
             n ? "\n" : "", name, v, more, archive, (unsigned)tgz_len);
}

static void setup_repository(void) {
    setup();
    index_text[0] = '\0';
    offer("foil", "1.0", "about: aerofoils\n", foil1, &key_mine);
    offer("geom", "1.0", NEEDS_BOTH, geom, &key_mine);
    offer("tui", "1.0", "", tui, &key_mine);
}

static void serve_index(void) {
    serve("index", index_text, strlen(index_text));
}

// --- shared libraries ------------------------------------------------------------------------------

static const entry_t libc1[] = {{"apps/libc/LICENSE", "free\n"}, {"lib/libc.so.1", "code 1\n"}, {0}};
static const entry_t libc2[] = {{"apps/libc/LICENSE", "free\n"}, {"lib/libc.so.1", "code 2\n"}, {0}};
static const entry_t libc_next[] = {{"lib/libc.so.2", "code 3\n"}, {0}};
static const entry_t libc_too[] = {{"lib/libc.so.1", "mine\n"}, {0}};
static const entry_t irc[] = {{"bin/irc", "#!/sys/bin/lua\n"}, {0}};
#define NEEDS_LIBC "needs: libc >= 1.1\n"

TEST(a_library_is_roots) {
    setup();
    pack_to("/p/libc-1.0.tgz", "libc", "1.0", "", libc1, &key_mine);
    pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc2, &key_mine);
    pack_to("/p/libc-2.0.tgz", "libc", "2.0", "", libc_next, &key_mine);
    pack_to("/p/libc2-1.0.tgz", "libc2", "1.0", "", libc_next, &key_mine);
    pack_to("/p/libmine-1.0.tgz", "libmine", "1.0", "", libc_too, &key_mine);
    as_alice();
    run("pkg install /p/libc-1.0.tgz");
    HAS("/p/libc-1.0.tgz: a shared library, which only root can install, for everybody\n");
    run("pkg install libc");
    HAS("libc: a shared library, which only root can install, for everybody\n");
    CHECK_EQ(requests, 0);
    CHECK(!there("/home/alice/lib") && !there("/home/alice/apps/libc") && !there("/var/lib"));
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/libc-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/lib/libc.so.1", "code 1\n") && holds("/var/apps/libc/LICENSE", "free\n"));
    CHECK_EQ(mode_of("/var/lib/libc.so.1", 0), 0644);
    CHECK_EQ(mode_of("/var/lib", 0), 0755);
    clean("/var");
    run("pkg install /p/libc-1.1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/lib/libc.so.1", "code 2\n"));
    // No version takes a library away, not with -f either; the next number is another package's, beside it.
    run("pkg install -f /p/libc-2.0.tgz");
    HAS("libc: lib/libc.so.1 would go away, and programs may need it\n");
    run("pkg install -f /p/libmine-1.0.tgz");
    HAS("libmine: lib/libc.so.1 is libc's\n");
    CHECK(holds("/var/lib/libc.so.1", "code 2\n") && !there("/var/lib/libc.so.2"));
    run("pkg install /p/libc2-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/lib/libc.so.1") && there("/var/lib/libc.so.2"));
    clean("/var");
    run("pkg remove libc");
    CHECK_EQ(failed_calls, 0);
    HAS("don't start any more if they need libc\n");
    CHECK(!there("/var/lib/libc.so.1") && there("/var/lib/libc.so.2"));
    clean("/var");
}

// --- files for Tab ------------------------------------------------------------------------------------

// What Tab offers after a program's name (program-tab.md): beside the program, in the system's area and in a home.
TEST(files_for_tab) {
    static const entry_t one[] = {{"bin/plot", "echo 1\n"}, {"tab/plot", ": a\n"}, {0}};
    static const entry_t two[] = {{"bin/plot", "echo 2\n"}, {0}}, thief[] = {{"bin/draw", "echo\n"}, {"tab/plot", ": b\n"}, {0}};
    setup();
    pack_to("/p/plot-1.tgz", "plot", "1", "", one, &key_mine);
    pack_to("/p/plot-2.tgz", "plot", "2", "", two, &key_mine);
    pack_to("/p/thief-1.tgz", "thief", "1", "", thief, &key_mine);
    as_alice();
    run("pkg install /p/plot-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/home/alice/tab/plot", ": a\n") && !there("/var/tab") && mode_of("/home/alice/tab/plot", ALICE) == 0644);
    clean("/home/alice");
    run("pkg remove plot");
    CHECK(failed_calls == 0 && !there("/home/alice/tab/plot"));
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/plot-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/tab/plot", ": a\n") && mode_of("/var/tab/plot", 0) == 0644 && mode_of("/var/tab", 0) == 0755);
    run("pkg install -f /p/thief-1.tgz");
    HAS("thief: tab/plot is plot's\n");
    CHECK(failed_calls == 1 && holds("/var/tab/plot", ": a\n"));
    run("pkg install /p/plot-2.tgz");                   // one that has none any more
    CHECK(failed_calls == 0 && there("/var/bin/plot") && !there("/var/tab/plot"));
    clean("/var");
}

// --- SOS's own manual ------------------------------------------------------------------------------

static const entry_t pages1[] = {{"sys/man/ls.txt", "ls 1\n"}, {"sys/man/old.txt", "old\n"}, {0}};
static const entry_t pages2[] = {{"sys/man/ls.txt", "ls 2\n"}, {"sys/man/new.txt", "new\n"}, {0}};

// Its pages are the only files that go outside the area, into /sys/man, and root alone installs them.
TEST(pages_of_the_system) {
    static const entry_t thief[] = {{"sys/man/ls.txt", "mine\n"}, {0}}, own[] = {{"man/ls.txt", "a package's\n"}, {0}};
    setup();
    pack_to("/p/pages-1.tgz", "pages", "1", "", pages1, &key_mine);
    pack_to("/p/pages-2.tgz", "pages", "2", "", pages2, &key_mine);
    pack_to("/p/thief-1.tgz", "thief", "1", "", thief, &key_mine);
    pack_to("/p/own-1.tgz", "own", "1", "", own, &key_mine);
    as_alice();
    run("pkg install /p/pages-1.tgz");
    HAS("only root can install it: it has pages of SOS's own manual");
    CHECK(failed_calls == 1 && !there("/sys/man/ls.txt") && !there("/home/alice/sys") && !there("/home/alice/apps/pages"));
    sh.login_uid = SHELL_UID_ROOT;
    // One copied there by hand is no package's.
    fs_mem_put("/sys/man/ls.txt", "by hand\n", 8);
    run("pkg install /p/pages-1.tgz");
    HAS("pages: /sys/man/ls.txt is there and no package's (-f replaces it)\n");
    CHECK(failed_calls == 1 && holds("/sys/man/ls.txt", "by hand\n"));
    run("pkg install -f /p/pages-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/sys/man/ls.txt", "ls 1\n") && mode_of("/sys/man/ls.txt", 0) == 0644 && mode_of("/sys/man", 0) == 0755);
    CHECK(!there("/var/sys") && !there("/var/man/ls.txt"));
    clean("/var");
    // Another package can't have the same page; one in /var/man is another.
    run("pkg install -f /p/thief-1.tgz");
    HAS("thief: sys/man/ls.txt is pages's\n");
    CHECK(failed_calls == 1 && holds("/sys/man/ls.txt", "ls 1\n"));
    run("pkg install /p/own-1.tgz");
    CHECK(failed_calls == 0 && holds("/var/man/ls.txt", "a package's\n") && holds("/sys/man/ls.txt", "ls 1\n"));
    // A page that the new version hasn't goes; one that root put there stays.
    fs_mem_put("/sys/man/mine.txt", "root's\n", 7);
    run("pkg install /p/pages-2.tgz");
    CHECK(failed_calls == 0 && holds("/sys/man/ls.txt", "ls 2\n") && there("/sys/man/new.txt") && !there("/sys/man/old.txt"));
    run("pkg remove pages");
    CHECK(failed_calls == 0 && !there("/sys/man/ls.txt") && !there("/sys/man/new.txt"));
    CHECK(there("/sys/man/mine.txt") && there("/var/man/ls.txt"));
    clean("/var");
}

// An update, a removal and a first install, each stopped after every piece of work: the next run leaves one version's pages, or none.
TEST(pages_of_the_system_stopped_anywhere) {
    for (int what = 0; what < 3; what++) {
        unsigned as[3] = {0};
        for (int n = 1;; n++) {
            setup();
            pack_to("/p/pages-1.tgz", "pages", "1", "", pages1, &key_mine);
            pack_to("/p/pages-2.tgz", "pages", "2", "", pages2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            if (what < 2)
                run("pkg install /p/pages-1.tgz");
            tick = 30000;
            cancel_after = n;
            run(what == 1 ? "pkg remove pages" : "pkg install /p/pages-2.tgz");
            const bool stopped = strstr(out, "stopped: ") != NULL;
            cancel_after = 0;
            run("pkg install /p/tui-1.tgz");
            CHECK_EQ(failed_calls, 0);
            const unsigned is = !there("/var/apps/pages") ? 0 : there("/sys/man/new.txt") ? 2 : 1;
            CHECK(there("/sys/man/ls.txt") == (is != 0) && (!is || holds("/sys/man/ls.txt", is == 1 ? "ls 1\n" : "ls 2\n")));
            CHECK(there("/sys/man/old.txt") == (is == 1) && there("/sys/man/new.txt") == (is == 2));
            as[is]++;
            clean("/var");
            if (!stopped)
                break;
        }
        const unsigned before = what < 2, after = what == 1 ? 0 : 2;
        CHECK(as[before] > 2 && as[after] > 2 && !as[3 - before - after]);
    }
}

// --- headers -----------------------------------------------------------------------------------------

static const entry_t stb1[] = {{"apps/stb/LICENSE", "free\n"}, {"include/old/deep/a.h", "1\n"}, {"include/stb.h", "1\n"}, {"include/sys/stb.h", "1\n"}, {"tab/stb", "1\n"}, {"tab/stbold", "1\n"}, {0}};
static const entry_t stb2[] = {{"apps/stb/LICENSE", "free\n"}, {"include/new/b.h", "2\n"}, {"include/stb.h", "2\n"}, {"include/sys/stb.h", "2\n"}, {"tab/stb", "2\n"}, {"tab/stbnew", "2\n"}, {0}};

// Any package may bring headers, and root alone installs it.
TEST(headers) {
    static const entry_t other[] = {{"include/sys/other.h", "o\n"}, {0}};
    static const entry_t same[] = {{"include/sys/stb.h", "o\n"}, {0}}, above[] = {{"include/sys", "o\n"}, {0}};
    static const entry_t beneath[] = {{"include/stb.h/x", "o\n"}, {0}}, near[] = {{"include/stb.hh", "o\n"}, {0}};
    setup();
    pack_to("/p/stb-1.tgz", "stb", "1", "", stb1, &key_mine);
    pack_to("/p/stb-2.tgz", "stb", "2", "", stb2, &key_mine);
    pack_to("/p/other-1.tgz", "other", "1", "about: a file in include/ it has not\n", other, &key_mine);
    pack_to("/p/same-1.tgz", "same", "1", "", same, &key_mine);
    pack_to("/p/above-1.tgz", "above", "1", "", above, &key_mine);
    pack_to("/p/beneath-1.tgz", "beneath", "1", "", beneath, &key_mine);
    pack_to("/p/near-1.tgz", "near", "1", "", near, &key_mine);
    as_alice();
    run("pkg install /p/stb-1.tgz");
    HAS("/p/stb-1.tgz: it brings headers for everybody, which only root can install\n");
    CHECK(failed_calls == 1 && !there("/home/alice/include") && !there("/home/alice/apps/stb") && !there("/var/include"));
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/stb-1.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/include/stb.h", "1\n") && holds("/var/include/sys/stb.h", "1\n") && holds("/var/include/old/deep/a.h", "1\n"));
    CHECK(mode_of("/var/include/sys/stb.h", 0) == 0644 && mode_of("/var/include", 0) == 0755 && mode_of("/var/include/sys", 0) == 0755);
    clean("/var");
    // No two packages have the same one, and none a file where the other has a directory.
    run("pkg install -f /p/same-1.tgz");
    HAS("same: include/sys/stb.h is stb's\n");
    run("pkg install -f /p/above-1.tgz");
    HAS("above: include/sys is stb's\n");
    run("pkg install -f /p/beneath-1.tgz");
    HAS("beneath: include/stb.h/x is stb's\n");
    run("pkg install /p/near-1.tgz /p/other-1.tgz");
    CHECK(failed_calls == 0 && there("/var/include/stb.hh"));
    // An update takes its old ones away, and the directories that are empty then; another's file keeps one.
    run("pkg install /p/stb-2.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/include/stb.h", "2\n") && holds("/var/include/new/b.h", "2\n") && !there("/var/include/old"));
    clean("/var");
    run("pkg remove stb");
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/var/include/new") && !there("/var/include/stb.h") && !there("/var/include/sys/stb.h"));
    CHECK(there("/var/include/sys/other.h") && there("/var/include/stb.hh"));
    run("pkg remove other near");
    CHECK(!there("/var/include/sys") && there("/var/include"));
    // Nor two that come together.
    run("pkg install /p/other-1.tgz /p/above-1.tgz");
    HAS("include/sys");
    HAS("nothing installed\n");
    CHECK(failed_calls > 0 && !there("/var/apps/other") && !there("/var/apps/above") && !there("/var/include/sys"));
    clean("/var");
}

static void stb_is(unsigned version) {          // 0: none
    CHECK(there("/var/include/stb.h") == (version != 0) && there("/var/include/sys") == (version != 0));
    CHECK(there("/var/include/old") == (version == 1) && there("/var/include/new") == (version == 2));
    CHECK(!version || (holds("/var/include/stb.h", version == 1 ? "1\n" : "2\n") && holds("/var/include/sys/stb.h", version == 1 ? "1\n" : "2\n")));
    CHECK(version != 1 || holds("/var/include/old/deep/a.h", "1\n"));
    CHECK(there("/var/tab/stb") == (version != 0) && (!version || holds("/var/tab/stb", version == 1 ? "1\n" : "2\n")));
    CHECK(there("/var/tab/stbold") == (version == 1) && there("/var/tab/stbnew") == (version == 2));
}

// An update, a removal and a first install, each stopped after every piece of work: the next run leaves one version's headers or the other's.
TEST(headers_stopped_anywhere) {
    for (int what = 0; what < 3; what++) {
        unsigned as[3] = {0};
        for (int n = 1;; n++) {
            setup();
            pack_to("/p/stb-1.tgz", "stb", "1", "", stb1, &key_mine);
            pack_to("/p/stb-2.tgz", "stb", "2", "", stb2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            if (what < 2)
                run("pkg install /p/stb-1.tgz");
            tick = 30000;
            cancel_after = n;
            run(what == 1 ? "pkg remove stb" : "pkg install /p/stb-2.tgz");
            const bool stopped = strstr(out, "stopped: ") != NULL;
            cancel_after = 0;
            run("pkg install /p/tui-1.tgz");
            CHECK_EQ(failed_calls, 0);
            const unsigned is = !there("/var/apps/stb") ? 0 : there("/var/include/new") ? 2 : 1;
            stb_is(is);
            as[is]++;
            clean("/var");
            if (!stopped)
                break;
        }
        const unsigned before = what < 2, after = what == 1 ? 0 : 2;
        CHECK(as[before] > 2 && as[after] > 2 && !as[3 - before - after]);
    }
}

// cc has one open: waited for, as for a library.
TEST(a_header_that_is_being_read) {
    fs_file_t reader;
    setup();
    pack_to("/p/stb-1.tgz", "stb", "1", "", stb1, &key_mine);
    run("pkg install /p/stb-1.tgz");
    CHECK_EQ(fs_open(&reader, &FS_SYSTEM, "/var/include/stb.h", FS_O_READ), FS_OK);
    run("pkg remove stb");
    HAS("/var/include/stb.h: in use, waiting\n");
    CHECK(failed_calls == 1 && there("/var/include/stb.h") && there("/var/apps/stb"));
    (void)fs_close(&reader);
    run("pkg remove stb");
    CHECK(failed_calls == 0 && !there("/var/include/stb.h"));
    clean("/var");
}

// pkg doesn't take itself away by a word too many.
TEST(base_stays_without_f) {
    static const entry_t base[] = {{"bin/pkg", "echo\n"}, {0}};
    setup();
    pack_to("/p/base-1.tgz", "base", "1", "", base, &key_mine);
    run("pkg install /p/base-1.tgz");
    CHECK_EQ(failed_calls, 0);
    run("pkg remove base");
    HAS("base has pkg itself");
    HAS("nothing removed\n");
    CHECK(failed_calls == 1 && there("/var/bin/pkg") && there("/var/apps/base"));
    run("pkg remove -f base");
    CHECK(failed_calls == 0 && !there("/var/bin/pkg"));
    clean("/var");
}

// Without a signature, as `just packages` makes them: root names the library, with or before what needs it, and says --unsigned.
TEST(a_library_without_a_signature) {
    for (int together = 0; together < 2; together++) {
        setup();
        pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc1, NULL);
        pack_to("/p/irc-1.0.tgz", "irc", "1.0", NEEDS_LIBC, irc, NULL);
        sh.login_uid = SHELL_UID_ROOT;
        run("pkg install /p/libc-1.1.tgz");
        CHECK(failed_calls && strstr(out, "--unsigned"));
        CHECK(!there("/var/lib/libc.so.1") && !there("/var/apps/libc"));
        run(together ? "pkg install --unsigned /p/libc-1.1.tgz /p/irc-1.0.tgz" : "pkg install --unsigned /p/libc-1.1.tgz");
        CHECK_EQ(failed_calls, 0);
        CHECK(holds("/var/lib/libc.so.1", "code 1\n"));
        CHECK_EQ(mode_of("/var/lib/libc.so.1", 0), 0644);
        if (!together) {
            run("pkg install --unsigned /p/irc-1.0.tgz");
            CHECK_EQ(failed_calls, 0);
        }
        CHECK(there("/var/apps/irc"));
        clean("/var");
        CHECK_EQ(requests, 0);
    }
}

// A home's package needs the library that the system has: never fetched for it, and said before anything is fetched.
TEST(a_library_for_a_home) {
    setup();
    index_text[0] = '\0';
    offer("irc", "1.0", NEEDS_LIBC, irc, &key_mine);
    offer("libc", "1.1", "", libc2, &key_mine);
    serve("index", index_text, strlen(index_text));
    pack_to("/p/irc-1.0.tgz", "irc", "1.0", NEEDS_LIBC, irc, &key_mine);
    pack_to("/p/libc-1.0.tgz", "libc", "1.0", "", libc1, &key_mine);
    pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc2, &key_mine);
    as_alice();
    run("pkg info /p/irc-1.0.tgz");
    HAS("missing:  libc (only root can install it)\n");
    for (unsigned from = 0; from < 2; from++) {
        requests = 0;
        run(from ? "pkg install irc" : "pkg install /p/irc-1.0.tgz");
        HAS("irc needs libc >= 1.1.0, which only root can install: 'pkg install libc' as root\n");
        CHECK_EQ(requests, from);                   // the index
        CHECK(!there("/home/alice/apps/irc") && !there("/home/alice/bin/irc"));
        clean("/home/alice");
    }
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/libc-1.0.tgz");
    as_alice();
    run("pkg install irc");
    HAS("irc needs libc >= 1.1.0, the system has 1.0.0: 'pkg update libc' as root\n");
    CHECK(!there("/home/alice/bin/irc"));
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/libc-1.1.tgz");
    as_alice();
    run("pkg info /p/irc-1.0.tgz");
    CHECK(!strstr(out, "missing"));
    run("pkg install irc");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/home/alice/bin/irc") && !there("/home/alice/lib") && !there("/home/alice/apps/libc"));
    clean("/home/alice");
    run("pkg remove irc");
    CHECK_EQ(failed_calls, 0);
    // For root it comes along as any need does, and stays while a package of the system needs it.
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg remove libc");
    CHECK_EQ(failed_calls, 0);
    run("pkg install irc");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/bin/irc") && holds("/var/lib/libc.so.1", "code 2\n"));
    run("pkg remove libc");
    HAS("irc needs libc >= 1.1.0\n");
    CHECK(there("/var/lib/libc.so.1"));
    clean("/var");
}

// A start reads the library while it is replaced or removed: pkg waits for it, a while.
static fs_file_t reader;
static unsigned reads_for;
static void reading(void) {
    if (!strstr(out, "in use, waiting"))        // the twin whose decoder is late waits for that too
        return;
    now_us += 500000;
    if (reads_for && !--reads_for)
        CHECK_EQ(fs_close(&reader), FS_OK);
}

TEST(a_library_that_is_being_read) {
    for (unsigned removal = 0; removal < 2; removal++)
        for (unsigned waits = 3; waits < 100; waits += 50) {
            setup();
            pack_to("/p/libc-1.0.tgz", "libc", "1.0", "", libc1, &key_mine);
            pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc2, &key_mine);
            pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
            run("pkg install /p/libc-1.0.tgz");
            CHECK_EQ(fs_open(&reader, &FS_SYSTEM, "/var/lib/libc.so.1", FS_O_READ), FS_OK);
            reads_for = waits;
            on_wait = reading;
            run(removal ? "pkg remove libc" : "pkg install /p/libc-1.1.tgz");
            on_wait = NULL;
            HAS("/var/lib/libc.so.1: in use, waiting\n");
            CHECK_EQ(failed_calls, waits > 50);
            if (waits > 50) {
                HAS(removal ? "libc: not removed: " : "libc: not installed: ");
                HAS("/var/lib/libc.so.1: in use by another command\n");
                CHECK(!there("/var/apps/.ready") && !there("/var/apps/.old"));      // nothing that a later run has to finish
                run("pkg list");
                HAS("1.0.0");
                CHECK(holds("/var/lib/libc.so.1", "code 1\n"));
                reads_for = 0;
                CHECK_EQ(fs_close(&reader), FS_OK);
                run("pkg install /p/tui-1.tgz");
                CHECK_EQ(failed_calls, 0);
                CHECK(holds("/var/lib/libc.so.1", "code 1\n"));
                run(removal ? "pkg remove libc" : "pkg install /p/libc-1.1.tgz");
                CHECK_EQ(failed_calls, 0);
            }
            CHECK(removal ? !there("/var/lib/libc.so.1") : holds("/var/lib/libc.so.1", "code 2\n"));
            clean("/var");
        }
}

// A launcher in use holds its package up in the same way. An ordinary user who reads one, or a library, doesn't: they lose it.
TEST(a_launcher_that_is_being_read) {
    for (unsigned user = 0; user < 2; user++) {
        fs_cred_t alice = FS_USER;
        alice.uid = ALICE;
        setup();
        pack_to("/p/foil-1.0.tgz", "foil", "1.0", "", foil1, &key_mine);
        pack_to("/p/foil-2.0.tgz", "foil", "2.0", "", foil2, &key_mine);
        pack_to("/p/libc-1.0.tgz", "libc", "1.0", "", libc1, &key_mine);
        pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc2, &key_mine);
        run("pkg install /p/foil-1.0.tgz /p/libc-1.0.tgz");
        fs_file_t library;
        CHECK_EQ(fs_open(&reader, user ? &alice : &FS_SYSTEM, "/var/bin/foil", FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&library, &alice, "/var/lib/libc.so.1", FS_O_READ), FS_OK);
        reads_for = 0;
        on_wait = reading;
        run("pkg install /p/foil-2.0.tgz");
        CHECK_EQ(failed_calls, !user);
        CHECK_EQ(whole_foil(), user ? AS_NEW : AS_OLD);
        run("pkg install /p/libc-1.1.tgz");
        on_wait = NULL;
        CHECK_EQ(failed_calls, 0);
        CHECK(!strstr(out, "in use") && holds("/var/lib/libc.so.1", "code 2\n"));
        char c;
        size_t n;
        CHECK_EQ(fs_read(&library, &c, 1, &n), FS_REVOKED);
        (void)fs_close(&library);
        (void)fs_close(&reader);
        clean("/var");
    }
}

// Opened after pkg has asked: waited for, and if that takes too long the next run finishes it, once the file is closed.
TEST(a_library_opened_too_late_to_be_asked_for) {
    for (unsigned stays = 0; stays < 2; stays++) {
        setup();
        pack_to("/p/libc-1.0.tgz", "libc", "1.0", "", libc1, &key_mine);
        pack_to("/p/libc-1.1.tgz", "libc", "1.1", "", libc2, &key_mine);
        pack_to("/p/tui-1.tgz", "tui", "1", "", tui, &key_mine);
        run("pkg install /p/libc-1.0.tgz");
        fs_mem_fail(FS_MEM_RENAME, 4, stays ? FS_IO : FS_BUSY);      // .ready, the old one out, the new one in, the library
        run("pkg install /p/libc-1.1.tgz");
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        CHECK_EQ(failed_calls, stays);
        HAS(stays ? "not finished: the next" : "/var/lib/libc.so.1: in use, waiting\n");
        if (stays) {
            CHECK_EQ(fs_open(&reader, &FS_SYSTEM, "/var/lib/libc.so.1", FS_O_READ), FS_OK);
            reads_for = 0;
            on_wait = reading;
            run("pkg install /p/tui-1.tgz");
            on_wait = NULL;
            HAS("finishing an earlier run: /var/lib/libc.so.1: in use");
            CHECK(failed_calls == 1 && holds("/var/lib/libc.so.1", "code 1\n"));
            CHECK_EQ(fs_close(&reader), FS_OK);
            run("pkg install /p/tui-1.tgz");
            CHECK_EQ(failed_calls, 0);
        }
        CHECK(holds("/var/lib/libc.so.1", "code 2\n"));
        clean("/var");
    }
}

// What a package says of itself is text: letters of every language stay, what steers a terminal or turns the text goes.
TEST(what_a_package_says_is_text) {
    // The first two-byte character of the tail lies over the end of a piece (63 bytes).
#define TAIL " and a tail of some more words, here \xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4"
    static const char about[] = "about: Fl\xc3\xbcgel \xe7\xbf\xbc a\xc2\x9b" "2Jb\xe2\x80\xae" "c\x9b" "d" TAIL "\n";
    static const char shown[] = "Fl\xc3\xbcgel \xe7\xbf\xbc a.2Jb.c.d" TAIL;
#undef TAIL
    char want[200];
    setup();
    index_text[0] = '\0';
    offer("foil", "1.0", about, foil1, &key_mine);
    serve_index();
    run("pkg available");
    CHECK_EQ(failed_calls, 0);
    snprintf(want, sizeof(want), "foil             1.0.0    %s  [1 KB]\n", shown);
    HAS(want);
    pack_to("/p/foil-1.0.tgz", "foil", "1.0", about, foil1, &key_mine);
    run("pkg info /p/foil-1.0.tgz");
    snprintf(want, sizeof(want), "about:    %s\n", shown);
    HAS(want);
}

// A key's name is its file's: text, before the question and in the list.
TEST(a_keys_name_is_text) {
    char line[300];
    setup();
    snprintf(line, sizeof(line), "%.*s J\xc3\xbcrgen\xe2\x80\xae" "a\xc2\x9b" "2J\n",
             (int)(strrchr(pub_other, ' ') - pub_other), pub_other);
    fs_mem_put("/p/k.pub", line, strlen(line));
    run("pkg key add /p/k.pub");
    HAS("  J\xc3\xbcrgen.a.2J\n");
    answer("yes");
    HAS("packages signed by J\xc3\xbcrgen.a.2J can be installed");
    run("pkg key");
    HAS("  J\xc3\xbcrgen.a.2J\n");
}

TEST(downloads) {
    setup_repository();
    serve_index();
    run("pkg available");
    CHECK_EQ(failed_calls, 0);
    HAS("foil             1.0.0    aerofoils  [1 KB]\n");
    run("pkg available aero");
    CHECK(strstr(out, "foil") && !strstr(out, "geom"));
    run("pkg available zzz");
    HAS("the repository has none like that");
    requests = 0;
    run("pkg install geom");
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(requests, 4);
    CHECK(net_waits >= 4);
    HAS("to download: geom 1.0.0, 1 KB\n");
    HAS("to download: tui 1.0.0");
    CHECK(there("/var/apps/geom/geom.lua") && there("/var/apps/foil/foil.lua") && there("/var/apps/tui/tui.lua"));
    clean("/var");
    run("pkg update");
    HAS("nothing newer");
    CHECK_EQ(failed_calls, 0);
    run("pkg install nosuch");
    HAS("nosuch: the repository has no such package");
    run("pkg update nosuch");
    HAS("nosuch: not installed");
    // A newer one, and `update` finds it.
    serve_nothing();
    offer("foil", "2.0", "", foil2, &key_mine);
    serve_index();
    run("pkg update");
    CHECK_EQ(failed_calls, 0);
    HAS("installed foil 2.0.0");
    CHECK_EQ(whole_foil(), AS_NEW);
    clean("/var");
}

// A download goes to the card a whole block at a time, whatever the pieces it comes in.
TEST(a_download_is_written_in_blocks) {
    static char data[20001];
    uint32_t x = 1;
    for (unsigned i = 0; i < sizeof(data) - 1; i++) {   // hardly compresses
        x = x * 1664525u + 1013904223u;
        data[i] = (char)('!' + (x >> 24) % 90);
    }
    const entry_t noisy[] = {{"apps/foil/foil.lua", data}, {NULL, NULL}};
    setup();
    index_text[0] = '\0';
    offer("foil", "1.0", "", noisy, &key_mine);
    CHECK(tgz_len > 3 * 4096 && tgz_len % 4096);
    unsigned blocks = (unsigned)(tgz_len + 4095) / 4096;
    strcpy(strstr(index_text, "size: "), "size: 99999\n");      // refused at its end: nothing else is written
    serve_index();
    unsigned before = fs_mem_calls(FS_MEM_WRITE);
    run("pkg install foil");
    HAS("foil-1.0.tgz: shorter than the index says");
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, blocks);
    for (unsigned nth = 1; nth <= blocks; nth++) {              // an error in any, the last one too, is told
        fs_mem_fail(FS_MEM_WRITE, nth, FS_IO);
        run("pkg install foil");
        CHECK(!strstr(out, "shorter than") && strstr(out, "foil-1.0.tgz: "));
        fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
        clean("/var");
    }
    unserve_last();
    snprintf(strstr(index_text, "size: "), 20, "size: %u\n", (unsigned)tgz_len);
    serve_index();
    run("pkg install foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(holds("/var/apps/foil/foil.lua", data));
    clean("/var");
}

TEST(a_repository_that_lies) {
    // An older package behind a newer number; a size that isn't so; no such file; not signed.
    setup_repository();
    pack("foil", "1.0", "about: aerofoils\n", foil1, &key_mine);
    serve("foil-9.tgz", tgz, tgz_len);
    char *end = index_text + strlen(index_text);
    snprintf(end, 200, "\nname: foil\nversion: 9\narchive: foil-9.tgz\nsize: %u\n", (unsigned)tgz_len);
    serve_index();
    run("pkg install foil");
    HAS("not the package the index says");
    CHECK(!there("/var/apps/foil"));
    clean("/var");
    snprintf(end, 200, "\nname: foil\nversion: 9\narchive: foil-9.tgz\nsize: %u\n", (unsigned)tgz_len - 1);
    unserve_last();
    serve_index();
    run("pkg install foil");
    HAS("foil-9.tgz: longer than the index says");
    snprintf(end, 200, "\nname: foil\nversion: 9\narchive: foil-9.tgz\nsize: %u\n", (unsigned)tgz_len + 1);
    unserve_last();
    serve_index();
    run("pkg install foil");
    HAS("foil-9.tgz: shorter than the index says");
    snprintf(end, 200, "\nname: foil\nversion: 9\narchive: foil-10.tgz\nsize: 5\n");
    unserve_last();
    serve_index();
    run("pkg install foil");
    HAS("foil-10.tgz: HTTP 404");
    clean("/var");
    setup_repository();
    offer("foil", "2.0", "", foil2, NULL);
    serve_index();
    run("pkg install foil");
    HAS(".get/foil-2.0.tgz: not signed\n");
    CHECK(!there("/var/apps/foil"));
    clean("/var");
}

// What only the index says is needed isn't installed.
TEST(an_index_that_adds_a_need) {
    static const entry_t extra[] = {{"bin/extra", "echo\n"}, {0}};
    setup();
    index_text[0] = '\0';
    pack("tui", "1.0", "", tui, &key_mine);
    serve("tui-1.0.tgz", tgz, tgz_len);
    snprintf(index_text, sizeof(index_text),
             "name: tui\nversion: 1.0\nneeds: extra\narchive: tui-1.0.tgz\nsize: %u\n", (unsigned)tgz_len);
    offer("extra", "1.0", "", extra, &key_mine);
    serve_index();
    run("pkg install tui");
    CHECK_EQ(failed_calls, 0);
    HAS("extra: not needed after all, left out");
    CHECK(there("/var/apps/tui/tui.lua") && !there("/var/apps/extra") && !there("/var/bin/extra"));
    clean("/var");
    // Nor a newer one than the package needs.
    serve_nothing();
    index_text[0] = '\0';
    pack("geom", "1.0", "needs: tui\n", geom, &key_mine);
    serve("geom-1.0.tgz", tgz, tgz_len);
    snprintf(index_text, sizeof(index_text),
             "name: geom\nversion: 1.0\nneeds: tui >= 2\narchive: geom-1.0.tgz\nsize: %u\n", (unsigned)tgz_len);
    offer("tui", "2.0", "", tui, &key_mine);
    serve_index();
    run("pkg install geom");
    CHECK_EQ(failed_calls, 0);
    HAS("tui: not needed after all, left out");
    CHECK(there("/var/apps/geom/geom.lua"));
    run("pkg info tui");
    HAS("version:  1.0.0");
    clean("/var");
}

TEST(indexes_refused) {
    setup();
    run("pkg available");
    HAS("index: HTTP 404");
    CHECK_EQ(failed_calls, 1);
    serve("index", "name: foil\nversion: 1\narchive: ../foil.tgz\nsize: 3\n", 51);
    run("pkg available");
    HAS("index line 3: bad archive name");
    serve_nothing();
    char *big = calloc(1, 70000);
    memset(big, '\n', 70000);
    serve("index", big, 70000);
    free(big);
    run("pkg available");
    HAS("too long for an index");
    serve_nothing();
    serve("index", "", 0);
    run("pkg available");
    HAS("the repository has none");
    CHECK_EQ(failed_calls, 0);
    CHECK(released() && !request_open);
}

TEST(another_repository) {
    setup_repository();
    serve_index();
    fs_mem_put(CARD_PKG_SOURCE, "https://example.org/pkgs\n", 25);
    repository = "https://example.org/pkgs/";
    run("pkg install foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/apps/foil"));
    requests = 0;
    static const char *const bad[] = {"http://example.org/", "https://", "https://a b/", "https://x/?q", ""};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        fs_mem_put(CARD_PKG_SOURCE, bad[i], strlen(bad[i]));
        run("pkg available");
        HAS("source: not an https:// address");
    }
    CHECK_EQ(requests, 0);
    CHECK(released());
}

TEST(a_download_stopped) {
    for (int n = 1; n < 60; n++) {
        setup_repository();
        serve_index();
        tick = 30000;
        cancel_after = n;
        run("pkg install geom");
        CHECK(released() && !request_open);
        cancel_after = 0;
        run("pkg install -f geom");
        CHECK_EQ(failed_calls, 0);
        CHECK(there("/var/apps/geom/geom.lua"));
        clean("/var");
    }
}

// --- the keys --------------------------------------------------------------------------------------

TEST(keys) {
    setup();
    run("pkg key");
    HAS("  julio's\n");
    CHECK(!strncmp(out, "SHA256:", 7));
    fs_mem_put("/p/k.pub", pub_other, strlen(pub_other));
    run("pkg key add /p/k.pub");
    HAS("  someone\n");
    answer("no");
    HAS("nothing changed");
    run("pkg key add /p/k.pub");
    answer(NULL);
    CHECK(holds(CARD_PKG_KEYS, pub_mine));
    // A file whose last line has no end, as an editor may leave it.
    fs_mem_put(CARD_PKG_KEYS, pub_mine, strlen(pub_mine) - 1);
    run("pkg key add /p/k.pub");
    answer("yes");
    HAS("packages signed by someone can be installed");
    CHECK(strstr(logged, " trusted: someone") != NULL);
    char both[300];
    snprintf(both, sizeof(both), "%s%s", pub_mine, pub_other);
    CHECK(holds(CARD_PKG_KEYS, both));
    pack_to("/p/b.tgz", "tui", "2.0", "", tui, &key_other);
    run("pkg install /p/b.tgz");
    CHECK_EQ(failed_calls, 0);
    run("pkg key add /p/k.pub");
    HAS("trusted already");
    run("pkg key remove nobody");
    HAS("no such key");
    snprintf(both, sizeof(both), "# mine\n\n%s%s# end", pub_other, pub_mine);
    fs_mem_put(CARD_PKG_KEYS, both, strlen(both));
    run("pkg key remove someone");
    CHECK_EQ(failed_calls, 0);
    snprintf(both, sizeof(both), "# mine\n\n%s# end", pub_mine);
    CHECK(holds(CARD_PKG_KEYS, both));
    // One key under two names goes whole.
    char twice[500];
    snprintf(twice, sizeof(twice), "%s%s%.*s again\n", pub_mine, pub_other,
             (int)(strlen(pub_other) - strlen(" someone\n")), pub_other);
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    run("pkg key remove again");
    CHECK(holds(CARD_PKG_KEYS, pub_mine));
    CHECK(strstr(out, "2 keys") == NULL);
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    run("pkg key remove someone");              // by the first of its names as well
    CHECK(holds(CARD_PKG_KEYS, pub_mine));
    run("pkg list");
    HAS("[signed by a key that isn't trusted]");
    // Two keys under one name go together.
    int bare = (int)(strlen(pub_other) - strlen(" someone\n"));
    snprintf(twice, sizeof(twice), "%s%.*s julio's\n# end\n", pub_mine, bare, pub_other);
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    run("pkg key remove julio's");
    HAS("2 keys removed");
    CHECK(holds(CARD_PKG_KEYS, "# end\n"));
    run("pkg key");
    HAS("no trusted keys");
    // All of them or none, and nothing said to be removed, when the file can't be saved.
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    CHECK(strstr(logged, "no longer trusted") != NULL);
    logged[0] = '\0';
    fs_mem_fail(FS_MEM_RENAME, 1, FS_IO);
    run("pkg key remove julio's");
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK(holds(CARD_PKG_KEYS, twice));
    CHECK(strstr(out, "removed") == NULL && strstr(logged, "no longer trusted") == NULL);
    // Spaces and line ends around a name aren't part of it.
    snprintf(twice, sizeof(twice), "%.*s  julio's \r\r\n", bare, pub_other);
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    run("pkg key");
    HAS("  julio's\n");
    run("pkg key remove julio's");
    CHECK(holds(CARD_PKG_KEYS, ""));
    fs_mem_put(CARD_PKG_KEYS, pub_mine, strlen(pub_mine));
    fs_mem_put("/p/k.pub", twice, strlen(twice));
    run("pkg key add /p/k.pub");
    HAS("another key has this name");
    snprintf(twice, sizeof(twice), "%.*s \r\r\n", bare, pub_other);
    fs_mem_put("/p/k.pub", twice, strlen(twice));
    run("pkg key add /p/k.pub");
    HAS("the key has no name");
    fs_mem_put("/p/k.pub", pub_other, strlen(pub_other));
    // The list is looked at again when the question is answered.
    fs_mem_put(CARD_PKG_KEYS, "", 0);
    run("pkg key add /p/k.pub");
    fs_mem_put(CARD_PKG_KEYS, pub_other, strlen(pub_other));
    answer("yes");
    HAS("trusted already");
    CHECK(holds(CARD_PKG_KEYS, pub_other));
    fs_mem_put(CARD_PKG_KEYS, "", 0);
    run("pkg key add /p/k.pub");
    snprintf(twice, sizeof(twice), "%.*s someone\n", (int)(strlen(pub_mine) - strlen(" julio's\n")), pub_mine);
    fs_mem_put(CARD_PKG_KEYS, twice, strlen(twice));
    answer("yes");
    HAS("another key has this name");
    CHECK(holds(CARD_PKG_KEYS, twice));
    fs_mem_put(CARD_PKG_KEYS, pub_mine, strlen(pub_mine));
    // What can't be added.
    fs_mem_put("/p/k.pub", "ssh-rsa AAAA me\n", 16);
    run("pkg key add /p/k.pub");
    HAS("not an ssh-ed25519 public key");
    snprintf(both, sizeof(both), "%s%s", pub_other, pub_other);
    fs_mem_put("/p/k.pub", both, strlen(both));
    run("pkg key add /p/k.pub");
    HAS("more than one key");
    fs_mem_put("/p/k.pub", pub_other, strlen(pub_other) - strlen(" someone\n"));
    run("pkg key add /p/k.pub");
    HAS("the key has no name");
    snprintf(both, sizeof(both), "%.*s julio's\n", (int)(strlen(pub_other) - strlen(" someone\n")), pub_other);
    fs_mem_put("/p/k.pub", both, strlen(both));
    run("pkg key add /p/k.pub");
    HAS("another key has this name");
    CHECK(ask_fn == NULL);
    // Only root changes them; everyone may look.
    as_alice();
    run("pkg key add /p/k.pub");
    HAS("needs root");
    run("pkg key remove julio's");
    HAS("needs root");
    run("pkg key");
    HAS("julio's");
    CHECK(released());
}

// The apps' own packages, made and signed by apps/pack.py with ssh-keygen (tests/pkg-packed.sh gives the directory).
static size_t host_file(const char *dir, const char *name, char *buf, size_t cap) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    size_t n = f ? fread(buf, 1, cap, f) : 0;
    if (f)
        fclose(f);
    CHECK(n < cap);
    return n;
}

TEST(the_apps_as_packed) {
    const char *dir = getenv("PKG_PACKED");
    if (!dir)
        return;
    static char buf[4 << 20];
    static char all[512];
    all[0] = '\0';
    setup();
    fs_mem_put(CARD_PKG_KEYS, buf, host_file(dir, "key.pub", buf, sizeof(buf)));
    size_t n = host_file(dir, "index", buf, sizeof(buf) - 1);
    serve("index", buf, n);
    buf[n] = '\0';
    char *names = strdup(buf);
    CHECK(names != NULL);
    for (char *line = strtok(names, "\n"); line; line = strtok(NULL, "\n"))
        if (!strncmp(line, "name: ", 6))
            snprintf(all + strlen(all), sizeof(all) - strlen(all), " %s", line + 6);
        else if (!strncmp(line, "archive: ", 9))
            serve(line + 9, buf, host_file(dir, line + 9, buf, sizeof(buf)));
    free(names);
    run("pkg install vlm web");
    if (failed_calls)
        printf("%s", out);
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/var/apps/geom/examples/fw1.json") && there("/var/bin/airfoil-seed") && there("/var/apps/tui/tui.lua"));
    CHECK(there("/var/apps/files/fs.lua") && !there("/var/apps/files/hostlfs.lua"));
    HAS("  foil-polars (lua)\n");
    HAS("  airfoil-seed (sh)\n");
    run("pkg list");
    CHECK_EQ(failed_calls, 0);
    CHECK(!strstr(out, "["));               // each signed by the key
    run("pkg update");
    HAS("nothing newer");
    char line[600];
    snprintf(line, sizeof(line), "pkg install -f%s", all);  // the rest of them, if it has more, and all again
    run(line);
    CHECK_EQ(failed_calls, 0);
    const bool manual = strstr(all, " man-pages") != NULL;
    CHECK(there("/sys/man/wifi.txt") == manual && !there("/sys/man/index.txt"));
    snprintf(line, sizeof(line), "pkg remove%s", all);
    run(line);
    CHECK_EQ(failed_calls, 0);
    CHECK(!there("/sys/man/wifi.txt"));
    run("pkg list");
    HAS("no packages");
    clean("/var");
}

// --- making one ------------------------------------------------------------------------------------

static void app_file(const char *rel, const char *text) {
    char path[80];
    snprintf(path, sizeof(path), "/p/foil/%s", rel);
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
}

static void setup_app(void) {
    setup();
    app_file("PKG.in", "name: foil\nversion: 1.0\nabout: aerofoils\nfiles: *.lua lib/*\nnot: bench.lua\n");
    app_file("foil.lua", "return 1\n");
    app_file("bench.lua", "no\n");
    app_file("notes.txt", "no\n");
    app_file("lib/old.lua", "old\n");
    app_file("bin/foil", "#!/sys/bin/lua\nfoil 1\n");
    app_file("bin/foilold", "echo old\n");
    app_file("man/foil.txt", "foil 1\n");
    strcpy(sh.cwd, "/p");
}

// The archive's tar, in `tar`; false if it isn't there or isn't one.
static bool open_made(const char *path) {
    size_t n = 0;
    if (fs_mem_get(path, (char *)tgz, sizeof(tgz), &n) != FS_OK)
        return false;
    z_stream z = {.zalloc = gz_zalloc, .zfree = gz_zfree, .next_in = tgz, .avail_in = (uInt)n,
                  .next_out = tar, .avail_out = sizeof(tar)};
    CHECK_EQ(inflateInit2(&z, 15 + 16), Z_OK);
    int end = inflate(&z, Z_FINISH);
    tar_len = sizeof(tar) - z.avail_out;
    inflateEnd(&z);
    return end == Z_STREAM_END && tar_len % 10240 == 0;
}

TEST(packed_and_installed) {
    static char want[4096];
    setup_app();
    run("pkg pack foil");
    CHECK_EQ(failed_calls, 0);
    HAS("  apps/foil/foil.lua\n  apps/foil/lib/old.lua\n  bin/foil\n  bin/foilold\n  man/foil.txt\n"
        "pkg: made /p/foil-1.0.tgz: 1 KB, 5 files, not signed\n");
    CHECK(released() && !there("/p/foil-1.0.tgz.part"));
    CHECK_EQ(mode_of("/p/foil-1.0.tgz", 0), 0644);
    // PKG first, with what the test's own packer writes for the same files.
    CHECK(open_made("/p/foil-1.0.tgz") && !strcmp((char *)tar, "apps/foil/PKG"));
    pkg_text(want, sizeof(want), "foil", "1.0", "about: aerofoils\n", foil1);
    CHECK(!memcmp(tar + 512, want, strlen(want)) && !tar[512 + strlen(want)]);
    run("pkg install foil-1.0.tgz");
    HAS("not signed (--unsigned takes it)");
    run("pkg install --unsigned foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(foil_is_there());
    clean("/var");
    // It is there already.
    run("pkg pack foil");
    HAS("/p/foil-1.0.tgz: already exists (-f replaces it)");
    CHECK_EQ(failed_calls, 1);
    app_file("foil.lua", "return 2\n");
    strcpy(sh.cwd, "/p/foil");
    run("pkg pack");
    CHECK_EQ(failed_calls, 0);
    CHECK(there("/p/foil/foil-1.0.tgz"));
    strcpy(sh.cwd, "/p");
    run("pkg pack -f /p/foil");
    CHECK_EQ(failed_calls, 0);
    CHECK(released());
    run("pkg install -f --unsigned foil-1.0.tgz");
    CHECK(holds("/var/apps/foil/foil.lua", "return 2\n"));
    // A user packs their own; where they may not write, nothing is made.
    as_alice();
    run("pkg pack /p/foil");
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(mode_of("/home/alice/foil-1.0.tgz", ALICE), 0644);
    strcpy(sh.cwd, "/p");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/p/foil-1.0.tgz"), FS_OK);
    run("pkg pack foil");
    CHECK_EQ(failed_calls, 1);
    CHECK(!there("/p/foil-1.0.tgz") && released());
}

static void not_packed(const char *line, const char *says) {
    run(line);
    HAS(says);
    CHECK_EQ(failed_calls, 1);
    CHECK(released());
    CHECK(!there("/p/foil-1.0.tgz") && !there("/p/foil-1.0.tgz.part"));
}

TEST(not_packed_and_why) {
    setup_app();
    not_packed("pkg pack -x", "usage: ");
    not_packed("pkg pack foil foil", "usage: ");
    not_packed("pkg pack nothing", "/p/nothing/PKG.in: ");
    not_packed("pkg pack foil/lib", "/p/foil/lib/PKG.in: ");
    app_file("PKG.in", "name: foil\nversion: 1.0\nfiles: *.lua\nwhat: x\n");
    not_packed("pkg pack foil", "/p/foil/PKG.in: line 4: unknown line");
    app_file("PKG.in", "name: foil\nversion: 1.0\nsys-man: man\n");
    not_packed("pkg pack foil", "PKG.in: line 3: SOS's own manual is packed on a computer");
    app_file("PKG.in", "name: foil\nversion: 1.0\nfiles: *.lua *.json\n");
    not_packed("pkg pack foil", "*.json: PKG.in names it, and there is no such file");
    // What an install would refuse isn't made.
    app_file("PKG.in", "name: foil\nversion: 1.0\nfiles: *.lua\n");
    app_file("man/Foil.txt", "x\n");
    not_packed("pkg pack foil", "man/Foil.txt: not a manual page's name");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/p/foil/man/Foil.txt"), FS_OK);
    app_file("tab/fiol", ": a\n");
    not_packed("pkg pack foil", "tab/fiol: the package has no program of that name");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/p/foil/tab/fiol"), FS_OK);
    app_file("x\nabout: evil\nneeds: a.lua", "x\n");
    not_packed("pkg pack foil", "control character in its name");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/p/foil/x\nabout: evil\nneeds: a.lua"), FS_OK);
    fs_mem_put("/p/foil-1.0.tgz.part", "mine", 4);
    run("pkg pack foil");
    HAS("foil-1.0.tgz.part: exists (move or remove it)");
    CHECK(holds("/p/foil-1.0.tgz.part", "mine") && released());
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/p/foil-1.0.tgz.part"), FS_OK);
    heap_free_now = 60 * 1024;
    not_packed("pkg pack foil", "not enough memory");
    heap_free_now = 300 * 1024;
    // Nothing but PKG.in.
    fs_mem_put("/p/none/PKG.in", "name: foil\nversion: 1.0\n", 24);
    not_packed("pkg pack none", "PKG.in: no files");
}

TEST(a_program_in_c_is_packed) {
    static const char *const files[] = {"  apps/foil/COPYRIGHT.musl\n", "  apps/foil/LICENSE\n", "  bin/foil\n"};
    setup();
    strcpy(sh.cwd, "/p");
    app_file("PKG.in", "name: foil\nversion: 1.0\nboard: psram\nbin: foil sdk/out/foil\ntree: sdk/out/card/licences\n"
                       "source: apps/foil=.\n");
    app_file("foil.c", "int main;\n");
    not_packed("pkg pack foil", "/p/foil/foil: not built yet");
    app_file("foil", "\177ELF program");
    not_packed("pkg pack foil", "they are in the package cc, which isn't installed");
    // Somebody's own directory of that name isn't the package.
    fs_mem_put("/var/apps/cc/LICENSE", "mine", 4);
    not_packed("pkg pack foil", "they are in the package cc, which isn't installed");
    static const entry_t cc[] = {{"apps/cc/COPYRIGHT.musl", "mit"}, {"apps/cc/LICENSE", "gpl"}, {"apps/cc/lib/crt1.o", "o"},
                                 {"bin/cc", "\177ELF"}, {0}};
    pack_to("/p/cc-1.0.tgz", "cc", "1.0", "", cc, &key_mine);
    run("pkg install -f /p/cc-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    fs_mem_put("/var/apps/cc/notes", "mine", 4);
    fs_mem_put("/home/alice/apps/cc/cc.c", "mine", 4);
    // Older than a source.
    fs_mem_set_time(T_NOW + 10);
    app_file("foil.c", "int main2;\n");
    not_packed("pkg pack foil", "/p/foil/foil: older than foil.c: build it again");
    app_file("foil", "\177ELF program");
    as_alice();
    run("pkg pack /p/foil");
    CHECK_EQ(failed_calls, 0);
    HAS(" 3 files, not signed");
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/p");
    run("pkg pack foil");
    CHECK_EQ(failed_calls, 0);
    HAS("its source package isn't made here");
    for (unsigned i = 0; i < 3; i++)
        HAS(files[i]);
    HAS(" 3 files, not signed");
    // With its file for Tab: its program comes from a `bin:` line.
    app_file("tab/foil", ": polar\n");
    run("pkg pack -f foil");
    CHECK_EQ(failed_calls, 0);
    HAS("  tab/foil\n");
    HAS(" 4 files, not signed");
    CHECK(released());
}

static char native_file[65536];

// A program that names shared libraries: PKG.in has to name their packages.
TEST(libraries_are_needed) {
    setup();
    strcpy(sh.cwd, "/p");
    FILE *f = fopen(NATIVE_DATA "/libs/use", "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    const size_t n = fread(native_file, 1, sizeof(native_file), f);
    fclose(f);
    CHECK_EQ(fs_mem_put("/p/foil/foil", native_file, n), FS_OK);
    app_file("PKG.in", "name: foil\nversion: 1.0\nboard: psram\nneeds: libone\nbin: foil x\n");
    not_packed("pkg pack foil", "/p/foil/foil uses libtwo.so.1: PKG.in has to say that it needs libtwo\n");
    CHECK(!strstr(out, "libone"));
    HAS("/p/foil/foil: 'needs' is incomplete\n");
    app_file("PKG.in", "name: foil\nversion: 1.0\nboard: psram\nneeds: libtwo >= 1.0, libone\nbin: foil x\n");
    CHECK_EQ(fs_mem_put("/p/foil/foil", native_file, 600), FS_OK);
    not_packed("pkg pack foil", "/p/foil/foil: ");
    CHECK_EQ(fs_mem_put("/p/foil/foil", native_file, n), FS_OK);
    run("pkg pack foil");
    CHECK(failed_calls == 0 && there("/p/foil-1.0.tgz") && released());
}

// A program in C is make's to build, which no program can start yet: what to run is said, and nothing is made.
TEST(built_by_hand) {
    setup();
    app_file("PKG.in", "name: foil\nversion: 1.0\nbin: foil sdk/out/foil\n");
    as_alice();
    run("pkg build /p/foil");
    CHECK_EQ(failed_calls, 1);
    HAS("pkg: build can't start 'make' yet. Run these instead:\n  cd /p/foil\n  make foil\n  cd /home/alice\n  pkg pack /p/foil\n");
    CHECK(!there("/home/alice/foil-1.0.tgz") && released());
    run("pkg build -f -s k /p/foil");           // the key isn't asked for, nor its passphrase
    HAS("  pkg pack -f -s k /p/foil\n");
    CHECK(failed_calls == 1 && !ask_fn && released());
    strcpy(sh.cwd, "/p/foil");
    run("pkg build");
    HAS("Run these instead:\n  make foil\n  pkg pack\n");
    CHECK_EQ(failed_calls, 1);
    app_file("PKG.in", "name: foil\nversion: 1.0\nbin: foil a foil.static b\n");
    run("pkg build");
    HAS("  make foil foil.static\n");
    strcpy(sh.cwd, "/home/alice");              // as it has to be typed
    static const char recipe[] = "name: foil\nversion: 1\nbin: foil x\n";
    CHECK_EQ(fs_mem_put("/p/it's/PKG.in", recipe, strlen(recipe)), FS_OK);
    run("pkg build /p/it's");
    HAS("  cd '/p/it'\\''s'\n");
    HAS("  pkg pack '/p/it'\\''s'\n");
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg build /p/foil");
    HAS("root doesn't build");
    CHECK_EQ(failed_calls, 1);
    // An app with nothing to compile is packed at once, if what it takes is there.
    app_file("PKG.in", "name: foil\nversion: 1.0\nfiles: foil.lua\nbuild-needs: stb\n");
    app_file("foil.lua", "return 1\n");
    as_alice();
    run("pkg build /p/foil");
    HAS("pkg: to build foil, stb is needed: it isn't installed\npkg: nothing built\n");
    CHECK(failed_calls == 1 && !there("/home/alice/foil-1.0.tgz") && released());
    app_file("PKG.in", "name: foil\nversion: 1.0\nfiles: foil.lua\n");
    run("pkg build /p/foil");
    CHECK(failed_calls == 0 && there("/home/alice/foil-1.0.tgz") && released());
    CHECK(fs_remove(&FS_SYSTEM, "/p/foil/foil.lua") == FS_OK && fs_remove(&FS_SYSTEM, "/home/alice/foil-1.0.tgz") == FS_OK);
    sh.login_uid = SHELL_UID_ROOT;
    // What has to be there to build it, each that isn't; the libraries it needs too, as they bring the headers, and no other need.
    app_file("PKG.in", "name: foil\nversion: 1.0\nbin: foil x\nbuild-needs: cc >= 1.4, stb\nneeds: libone >= 2, tui\n");
    static const entry_t cc[] = {{"bin/cc", "\177ELF"}, {0}}, stb[] = {{"include/stb.h", "1\n"}, {0}}, one[] = {{"lib/libone.so.1", "c"}, {0}};
    pack_to("/p/cc-1.3.tgz", "cc", "1.3", "", cc, &key_mine);
    pack_to("/p/cc-1.4.tgz", "cc", "1.4", "", cc, &key_mine);
    pack_to("/p/stb-1.tgz", "stb", "1", "", stb, &key_mine);
    pack_to("/p/libone-2.tgz", "libone", "2", "", one, &key_mine);
    run("pkg install /p/cc-1.3.tgz");
    as_alice();
    run("pkg build /p/foil");
    HAS("pkg: to build foil, cc >= 1.4.0 is needed: installed is 1.3.0\n");
    HAS("pkg: to build foil, stb is needed: it isn't installed\n");
    HAS("pkg: to build foil, libone >= 2.0.0 is needed: it isn't installed\n");
    HAS("nothing built\n");
    CHECK(failed_calls == 1 && !strstr(out, "tui") && !strstr(out, "make") && released());
    sh.login_uid = SHELL_UID_ROOT;
    run("pkg install /p/stb-1.tgz /p/libone-2.tgz");
    CHECK_EQ(failed_calls, 0);
    as_alice();
    run("pkg install /p/cc-1.4.tgz");           // her own counts before the system's
    CHECK_EQ(failed_calls, 0);
    run("pkg build /p/foil");
    HAS("  make foil\n");
    setup_app();                                // nothing to compile: packed
    as_alice();
    run("pkg build /p/foil");
    CHECK(failed_calls == 0 && there("/home/alice/foil-1.0.tgz") && released());
}

static unsigned change_at;
static void change_a_file(void) {
    if ((unsigned)steps == change_at)
        app_file("lib/old.lua", steps & 1 ? "new\n" : "longer than it was\n");
}

// The directory of the package's temporary gets another directory in its place, with a file of
// that name: the file stays, and no package is made.
static bool dirs_moved;
static const char *moving, *stash;      // the output's directory, and what takes its name
static int stop_after_move;
static void move_dirs(void) {
    char part[64];
    snprintf(part, sizeof(part), "%s/foil-1.0.tgz.part", moving);
    if (dirs_moved || !there(part))
        return;
    dirs_moved = true;
    CHECK_EQ(fs_rename(&FS_ROOT, moving, "/old", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, stash, moving, 0), FS_OK);
    if (stop_after_move)
        cancel_after = steps + 1;
}

// `pack` and `build`, ended or stopped.
TEST(packing_leaves_another_file_in_the_temporarys_place) {
    for (int way = 0; way < 4; way++) {
        bool build = way & 1;
        setup_app();
        if (build)                              // with nothing to compile it packs
            as_alice();
        moving = build ? "/home/alice" : "/p";
        stash = "/stash";
        stop_after_move = way & 2;
        CHECK_EQ(fs_mkdir(&FS_ROOT, stash), FS_OK);
        char at[64], out_path[64];
        snprintf(at, sizeof(at), "%s/foil-1.0.tgz.part", stash);
        CHECK_EQ(fs_mem_put(at, "theirs", 6), FS_OK);
        tick = 30000;
        dirs_moved = false;
        before_step = move_dirs;
        run(build ? "pkg build /p/foil" : "pkg pack foil");
        before_step = NULL;
        cancel_after = 0;
        CHECK(dirs_moved);
        snprintf(at, sizeof(at), "%s/foil-1.0.tgz.part", moving);
        snprintf(out_path, sizeof(out_path), "%s/foil-1.0.tgz", moving);
        CHECK(there(at) && !there(out_path));
        HAS("foil-1.0.tgz.part is left: another file is in");
    }
}

// Stopped, on another card, or with a file changed under it, at any step: a whole archive or none.
TEST(packing_stopped_anywhere) {
    unsigned none = 0, changed = 0;
    for (unsigned way = 0; way < 3; way++)
        for (int n = 1; n < 400; n++) {
            setup_app();
            tick = 30000;                       // one piece of work a step
            cancel_after = way == 0 ? n : 0;
            swap_after = way == 1 ? n : 0;
            change_at = (unsigned)n;
            before_step = way == 2 ? change_a_file : NULL;
            run("pkg pack foil");
            before_step = NULL;
            cancel_after = swap_after = 0;
            CHECK(heap_tag_used(HEAP_FILES) == 0 && heap_tag_used(HEAP_ZLIB) == 0);
            CHECK(fs_mem_open_files() == 0 && fs_mem_dirs_open(NULL) == 0);
            bool made = strstr(out, "pkg: made ") != NULL;
            CHECK_EQ(made, !failed_calls);
            changed += strstr(out, "changed while it was packed") != NULL;
            if (way != 1) {
                CHECK_EQ(there("/p/foil-1.0.tgz"), made);
                CHECK(!there("/p/foil-1.0.tgz.part"));
                CHECK(!made || open_made("/p/foil-1.0.tgz"));
            }
            none += !made;
            if (steps < n)
                break;
        }
    CHECK(none > 40 && changed > 5);
}

TEST(packing_with_an_error) {
    static const fs_err_t with[] = {FS_IO, FS_NOSPC};
    unsigned none = 0;
    for (unsigned w = 0; w < 2; w++)
        for (unsigned op = w ? FS_MEM_WRITE : 0; op < (w ? FS_MEM_WRITE + 1u : FS_MEM_OPS); op++)
            for (unsigned nth = 1; nth < 100; nth++) {
                setup_app();
                unsigned before = fs_mem_calls((fs_mem_op_t)op);
                fs_mem_fail((fs_mem_op_t)op, nth, with[w]);
                run("pkg pack foil");
                bool reached = fs_mem_calls((fs_mem_op_t)op) - before >= nth, made = !failed_calls;
                fs_mem_fail((fs_mem_op_t)op, 0, FS_OK);
                CHECK(released());
                CHECK_EQ(there("/p/foil-1.0.tgz"), made);
                CHECK(!made || open_made("/p/foil-1.0.tgz"));
                CHECK(fs_mem_open_files() == 0 && (op == FS_MEM_CLOSEDIR || fs_mem_dirs_open(NULL) == 0));
                CHECK(op == FS_MEM_REMOVE || !there("/p/foil-1.0.tgz.part"));
                none += !made;
                if (!reached)
                    break;
            }
    CHECK(none > 20);
}

// --- signing -------------------------------------------------------------------------------------

static size_t card_file(const char *path, uint8_t *to, size_t cap) {
    fs_file_t f;
    size_t n = 0;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_READ), FS_OK);
    CHECK_EQ(fs_read(&f, to, cap, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    return n;
}

// `pkg key new <file>`, with the passphrase typed twice.
static void new_key(const char *line, const char *pass, const char *again) {
    run(line);
    CHECK(ask_fn != NULL && !files_busy());
    answer(pass);
    if (ask_fn)
        answer(again);
    CHECK(!ask_fn);
}

static void sign_with(const char *line, const char *pass) {
    run(line);
    CHECK(ask_fn != NULL && !files_busy());
    if (ask_fn)
        answer(pass);
}

TEST(signed_here) {
    setup_app();
    as_alice();
    new_key("pkg key new k", "a passphrase", "a passphrase");
    CHECK_EQ(failed_calls, 0);
    HAS("  alice\n");
    HAS("/home/alice/k, for you alone");
    CHECK_EQ(mode_of("/home/alice/k", ALICE), 0600);
    CHECK_EQ(mode_of("/home/alice/k.pub", ALICE), 0644);
    CHECK(released());
    run("pkg key new k");                       // never over one that is there
    HAS("/home/alice/k: exists; not replaced");
    CHECK(failed_calls == 1 && !ask_fn);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/alice/k.pub"), FS_OK);

    sign_with("pkg pack -s k /p/foil", "a passphrase");
    CHECK_EQ(failed_calls, 0);
    HAS("pkg: made /home/alice/foil-1.0.tgz: 1 KB, 5 files, signed by alice\n");
    CHECK(released());
    CHECK(open_made("/home/alice/foil-1.0.tgz"));
    CHECK(strstr((char *)tar + 512, "file: ") && memmem(tar, tar_len, "apps/foil/PKG.sig", 17));
    // Nobody trusts it yet; then it is installed like any other.
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/home/alice");
    run("pkg install foil-1.0.tgz");
    CHECK_EQ(failed_calls, 1);
    new_key("pkg key new r root's", "a passphrase", "a passphrase");
    CHECK_EQ(failed_calls, 0);
    run("pkg key add r.pub");
    answer("yes");
    HAS("packages signed by root's can be installed");
    sign_with("pkg pack -f -s r /p/foil", "a passphrase");
    HAS("signed by root's");
    run("pkg install foil-1.0.tgz");
    CHECK_EQ(failed_calls, 0);
    CHECK(foil_is_there());
}

TEST(not_signed_and_why) {
    setup_app();
    as_alice();
    static const char *const no_file[] = {"pkg pack -s", "pkg pack -s k -s k /p/foil", "pkg key new", "pkg key new -x",
                                          "pkg key new a b c"};
    for (unsigned i = 0; i < sizeof(no_file) / sizeof(no_file[0]); i++) {
        run(no_file[i]);
        CHECK(failed_calls == 1 && !ask_fn);
        HAS("usage: ");
    }
    run("pkg pack -s nokey /p/foil");
    CHECK(failed_calls == 1 && !ask_fn && released());
    HAS("pkg: nokey: ");
    CHECK_EQ(fs_mem_put("/home/alice/k", "ssh-ed25519 AAAA\n", 17), FS_OK);
    run("pkg pack -s k /p/foil");
    CHECK(failed_calls == 1 && !ask_fn && released());
    HAS("pkg: k: not an OpenSSH private key");
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/alice/k"), FS_OK);
    new_key("pkg key new k", "a passphrase", "a passphrase");
    static const char *const wrong[] = {"not it", "", NULL};
    for (unsigned i = 0; i < 3; i++) {
        sign_with("pkg pack -s k /p/foil", wrong[i]);
        CHECK(failed_calls == 1 && released() && !there("/home/alice/foil-1.0.tgz"));
        if (!i)
            HAS("/home/alice/k: wrong passphrase\npkg: nothing packed\n");
    }
    // The key made in the app's own directory, by a recipe that takes everything.
    strcpy(sh.cwd, "/p/foil");
    CHECK_EQ(fs_mem_put("/p/foil/PKG.in", "name: foil\nversion: 1.0\nfiles: *\n", 33), FS_OK);
    uint8_t key[OPENSSHKEY_TEXT_MAX];
    CHECK_EQ(fs_mem_put("/p/foil/k", key, card_file("/home/alice/k", key, sizeof(key))), FS_OK);
    strcpy(sh.cwd, "/home/alice");
    sign_with("pkg pack -s k /p/foil", "a passphrase");
    HAS("/p/foil/k: a private key");
    CHECK(failed_calls == 1 && released() && !there("/home/alice/foil-1.0.tgz"));
    run("pkg pack /p/foil");
    HAS("/p/foil/k: a private key");
    static const struct {
        const char *text;
        bool refused;
    } first[] = {{"-----BEGIN EC PRIVATE KEY-----\n", true}, {"-----BEGIN PRIVATE KEY-----", true},
                 {"-----BEGIN PUBLIC KEY-----\nPRIVATE KEY-----\n", false}, {"-----BEGIN PRIVATE KEY----", false}};
    for (unsigned i = 0; i < sizeof(first) / sizeof(first[0]); i++) {
        CHECK_EQ(fs_mem_put("/p/foil/k", first[i].text, strlen(first[i].text)), FS_OK);
        run("pkg pack -f /p/foil");
        CHECK_EQ(failed_calls, first[i].refused);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/alice/foil-1.0.tgz"), FS_OK);
    // New keys: too short, not the same twice, given up, no random numbers.
    static const char *const pass[][3] = {{"short", NULL, "at least 8"}, {"a passphrase", "a passphrasE", "differ"},
                                          {NULL, NULL, "stopped"}, {"a passphrase", NULL, "stopped"}};
    for (unsigned i = 0; i < sizeof(pass) / sizeof(pass[0]); i++) {
        new_key("pkg key new n", pass[i][0], pass[i][1]);
        CHECK(failed_calls == 1 && released() && !there("/home/alice/n") && !there("/home/alice/n.pub"));
        HAS(pass[i][2]);
    }
    not_ready = "a check failed";
    run("pkg key new n");
    HAS("its random numbers: a check failed");
    CHECK(failed_calls == 1 && !ask_fn && released());
    not_ready = NULL;
    run("pkg key new n");
    answer("a passphrase");
    not_ready = "a check failed";               // between the passphrase and the key
    answer("a passphrase");
    not_ready = NULL;
    HAS("a check failed");
    CHECK(failed_calls == 1 && !ask_fn);
    run("pkg key new n ' x'");
    CHECK(failed_calls == 1 && !ask_fn);
    CHECK_EQ(fs_mem_put("/home/alice/n.pub", "x", 1), FS_OK);
    run("pkg key new n");
    HAS("/home/alice/n.pub: exists; not replaced");
    CHECK(failed_calls == 1 && !ask_fn && released());
}

// Both files or neither, and nothing left behind.
static void both_or_none(bool can_remove) {
    CHECK(heap_tag_used(HEAP_FILES) == 0 && fs_mem_open_files() == 0);
    if (can_remove) {
        CHECK_EQ(there("/home/alice/k"), !failed_calls);
        CHECK_EQ(there("/home/alice/k.pub"), !failed_calls);
    }
}

#define KDF_STEPS 32                        // of a passphrase with one round: two hashes of 64 turns, four a step

TEST(a_key_stopped_anywhere) {
    unsigned none = 0;
    for (unsigned way = 0; way < 2; way++)
        for (int n = 1; n < 100; n = n == 3 ? KDF_STEPS - 1 : n + 1) {     // the steps between are all alike
            setup_app();
            as_alice();
            tick = 30000;
            cancel_after = way ? 0 : n;
            swap_after = way ? n : 0;
            new_key("pkg key new k", "a passphrase", "a passphrase");
            cancel_after = swap_after = 0;
            both_or_none(!way);                 // on another card it has no business
            none += failed_calls != 0;
            if (steps < n)
                break;
        }
    CHECK(none > 8);
}

TEST(a_key_with_an_error) {
    unsigned none = 0;
    for (unsigned op = 0; op < FS_MEM_OPS; op++)
        for (unsigned nth = 1; nth < 40; nth++) {
            setup_app();
            as_alice();
            unsigned before = fs_mem_calls((fs_mem_op_t)op);
            fs_mem_fail((fs_mem_op_t)op, nth, FS_IO);
            run("pkg key new k");
            if (ask_fn) {
                answer("a passphrase");
                answer("a passphrase");
            }
            bool reached = fs_mem_calls((fs_mem_op_t)op) - before >= nth;
            fs_mem_fail((fs_mem_op_t)op, 0, FS_OK);
            both_or_none(op != FS_MEM_REMOVE);
            none += failed_calls != 0;
            if (!reached)
                break;
        }
    CHECK(none > 5);
}

// A key and a package signed with it, for ssh-keygen to look at (tests/pkg-packed.sh).
TEST(signed_for_a_pc) {
    static const char *const names[] = {"k", "k.pub", "foil-1.0.tgz"};
    const char *dir = getenv("PKG_SIGNED");
    if (!dir)
        return;
    setup_app();
    as_alice();
    new_key("pkg key new k made-on-a-board", "a passphrase", "a passphrase");
    sign_with("pkg pack -s k /p/foil", "a passphrase");
    CHECK_EQ(failed_calls, 0);
    for (unsigned i = 0; i < 3; i++) {
        static uint8_t buf[1 << 16];
        char path[600], at[64];
        snprintf(at, sizeof(at), "/home/alice/%s", names[i]);
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        size_t n = card_file(at, buf, sizeof(buf));
        FILE *f = fopen(path, "wb");
        CHECK(f && n && fwrite(buf, 1, n, f) == n && fclose(f) == 0);
    }
    // And one of ssh-keygen's own.
    static char pc[OPENSSHKEY_TEXT_MAX];
    CHECK_EQ(fs_mem_put("/home/alice/pc", pc, host_file(dir, "pc", pc, sizeof(pc))), FS_OK);
    sign_with("pkg pack -f -s pc /p/foil", "from a PC");
    CHECK_EQ(failed_calls, 0);
    HAS("signed by a PC's key\n");
}

TEST(signing_stopped_anywhere) {
    static uint8_t key[OPENSSHKEY_TEXT_MAX];
    unsigned none = 0;
    setup_app();
    as_alice();
    new_key("pkg key new k", "a passphrase", "a passphrase");
    size_t len = card_file("/home/alice/k", key, sizeof(key));
    for (unsigned way = 0; way < 2; way++)
        for (int n = 1; n < 100; n = n == 3 ? KDF_STEPS - 1 : n + 1) {     // the steps between are all alike
            setup_app();
            as_alice();
            CHECK_EQ(fs_mem_put("/home/alice/k", key, len), FS_OK);
            tick = 30000;
            cancel_after = way ? 0 : n;
            swap_after = way ? n : 0;
            sign_with("pkg pack -s k /p/foil", "a passphrase");
            cancel_after = swap_after = 0;
            CHECK(heap_tag_used(HEAP_FILES) == 0 && fs_mem_open_files() == 0);
            if (!way)
                CHECK_EQ(there("/home/alice/foil-1.0.tgz"), !failed_calls);
            none += failed_calls != 0;
            if (steps < n)
                break;
        }
    CHECK(none > 30);
}

// Each app's PKG made here is the one pack.py made (tests/pkg-packed.sh): <app>.files has its files' names.
TEST(the_apps_packed_here) {
    const char *dir = getenv("PKG_SOURCES");
    if (!dir)
        return;
    static char list[1 << 16], buf[4 << 20], name[64], path[600];
    unsigned apps = 0, listed = 0;
    list[host_file(dir, "apps", list, sizeof(list) - 1)] = '\0';
    char *names = strdup(list), *rest = NULL;
    CHECK(names != NULL);
    for (char *app = strtok_r(names, "\n", &rest); app; app = strtok_r(NULL, "\n", &rest)) {
        listed++;
        setup();
        strcpy(sh.cwd, "/p");
        snprintf(name, sizeof(name), "%s.files", app);
        list[host_file(dir, name, list, sizeof(list) - 1)] = '\0';
        char *at = NULL;
        for (char *f = strtok_r(list, "\n", &at); f; f = strtok_r(NULL, "\n", &at)) {
            size_t n = host_file(dir, f, buf, sizeof(buf));
            snprintf(path, sizeof(path), "/p/%s", f);
            CHECK_EQ(fs_mem_put(path, buf, n), FS_OK);
        }
        snprintf(path, sizeof(path), "pkg pack %s", app);
        run(path);
        if (failed_calls)
            printf("%s", out);
        CHECK_EQ(failed_calls, 0);
        char *made = strstr(out, "pkg: made ");
        CHECK(made != NULL);
        if (!made)
            continue;
        made += 10;
        made[strcspn(made, ":")] = '\0';
        size_t n = 0;
        static uint8_t gz[4 << 20], first[1 << 16];
        CHECK_EQ(fs_mem_get(made, (char *)gz, sizeof(gz), &n), FS_OK);
        z_stream z = {.zalloc = gz_zalloc, .zfree = gz_zfree, .next_in = gz, .avail_in = (uInt)n,
                      .next_out = first, .avail_out = sizeof(first)};
        CHECK_EQ(inflateInit2(&z, 15 + 16), Z_OK);
        (void)inflate(&z, Z_SYNC_FLUSH);
        inflateEnd(&z);
        snprintf(name, sizeof(name), "%s.PKG", app);
        n = host_file(dir, name, buf, sizeof(buf));
        CHECK_EQ(strtoul((char *)first + 124, NULL, 8), n);
        CHECK(!memcmp(first + 512, buf, n));
        apps++;
    }
    free(names);
    CHECK(listed > 0);
    CHECK_EQ(apps, listed);
}

TEST_MAIN(RUN(packed_and_installed); RUN(not_packed_and_why); RUN(a_program_in_c_is_packed); RUN(built_by_hand); RUN(libraries_are_needed); RUN(files_for_tab); RUN(pages_of_the_system); RUN(pages_of_the_system_stopped_anywhere); RUN(headers); RUN(headers_stopped_anywhere); RUN(a_header_that_is_being_read); RUN(base_stays_without_f); RUN(packing_stopped_anywhere); RUN(packing_leaves_another_file_in_the_temporarys_place);
          RUN(packing_with_an_error); RUN(signed_here); RUN(not_signed_and_why);
          RUN(a_key_stopped_anywhere); RUN(a_key_with_an_error); RUN(signing_stopped_anywhere); RUN(signed_for_a_pc); RUN(the_apps_packed_here);
          RUN(root_installs_for_everyone); RUN(in_lua_is_said); RUN(one_at_a_time); RUN(a_user_installs_at_home); RUN(an_update_keeps_a_program_closed); RUN(a_program_stays_closed_over_an_unfinished_update); RUN(an_update_takes_the_old_files_away);
          RUN(needs_are_found_beside_it);
          RUN(a_library_is_roots); RUN(a_library_without_a_signature); RUN(a_library_for_a_home); RUN(a_library_that_is_being_read); RUN(a_launcher_that_is_being_read); RUN(a_library_opened_too_late_to_be_asked_for); RUN(signatures); RUN(unsigned_is_for_what_is_named); RUN(a_signature_out_of_place); RUN(an_archive_must_match_its_list); RUN(not_packages);
          RUN(what_cant_be_looked_at_is_not_replaced);
    RUN(a_removal_needs_no_room_for_archives);
    RUN(names_that_are_taken);
    RUN(a_program_that_runs_lines); RUN(what_is_typed); RUN(stopped_anywhere_it_is_finished_or_undone);
          RUN(thrown_away_and_stopped); RUN(thrown_away_by_the_next_run); RUN(a_removal_stopped_anywhere); RUN(a_removal_of_two_stopped);
          RUN(an_update_with_an_io_error); RUN(an_update_short_of_memory);
          RUN(an_update_with_no_room); RUN(a_removal_with_an_error); RUN(what_is_in_use_is_not_removed); RUN(a_need_that_cannot_be_read); RUN(what_is_in_use_stays); RUN(a_card_that_changes_or_is_full);
          RUN(what_a_package_says_is_text);
    RUN(a_keys_name_is_text); RUN(downloads); RUN(a_download_is_written_in_blocks); RUN(a_repository_that_lies); RUN(an_index_that_adds_a_need); RUN(indexes_refused); RUN(another_repository);
          RUN(a_download_stopped); RUN(keys); RUN(the_apps_as_packed);
          serve_nothing();)
