// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for apps/base/pkg: the PKG file (pkgfile.c), what an install or removal may do and in what order
// (pkgplan.c), an app's PKG.in (pkgrecipe.c), and OpenSSH's signatures and the trusted keys (sshsig.c), over signatures that `ssh-keygen -Y
// sign` made with throwaway keys. docs/design/packages.md §3, §5, §7.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/ed25519.h>

#include "pkg/pkgfile.h"
#include "pkg/pkgplan.h"
#include "pkg/pkgrecipe.h"
#include "pkg/bcryptkdf.h"
#include "pkg/opensshkey.h"
#include "pkg/sosnames.h"
#include "pkg/sshsig.h"
#include "test.h"

#define H0 "0000000000000000000000000000000000000000000000000000000000000000"
#define H1 "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
#define HEAD "name: foil\nversion: 1.2\n"
#define ONE "file: " H0 " apps/foil/foil.lua\n"

static const char *why(const char *text) {
    static pkg_t p;
    unsigned line;
    const char *w = pkg_read(text, strlen(text), &p, &line);
    return w ? w : "";
}
#define WHY(text, expected) CHECK(!strcmp(why(text), expected))

TEST(names_that_only_sos_has) {
    static const char *const own[] = {"sudo", "su", "login", "passwd", "secret", "key", "user", "ssh", "wifi", "native", "which", "help", "sh", "chmod",
                                      "groups", "fw", "console", "time", "route", "doas", "chgrp"};
    for (unsigned i = 0; i < sizeof(own) / sizeof(*own); i++)
        CHECK(pkg_name_sos_only(own[i]));
    static const char *const free_[] = {"pkg", "less", "edit", "man", "watch", "tar", "unzip", "more", "lua", "python", "irc", "ls", "sud", "sudox", "Sudo", ""};
    for (unsigned i = 0; i < sizeof(free_) / sizeof(*free_); i++)
        CHECK(!pkg_name_sos_only(free_[i]));
}

TEST(a_whole_file) {
    static const char text[] = HEAD "about: 2D airfoil analysis\nneeds: airfoils >= 1.0.3, tui\n"
        "board: psram\nfile: " H1 " apps/foil/a b.lua\n" ONE "file: " H0 " bin/foil\nfile: " H0 " man/foil.txt\n";
    pkg_t p;
    pkg_file_t f;
    unsigned line;
    char v[PKG_VERSION_TEXT];
    CHECK(!pkg_read(text, sizeof(text) - 1, &p, &line));
    CHECK(!strcmp(p.name, "foil") && !strcmp(p.about, "2D airfoil analysis") && p.psram);
    CHECK(!strcmp(pkg_version_text(&p.version, v), "1.2.0"));
    CHECK_EQ(p.needs_n, 2);
    CHECK(!strcmp(p.needs[0].name, "airfoils") && !strcmp(p.needs[1].name, "tui"));
    CHECK(!strcmp(pkg_version_text(&p.needs[0].least, v), "1.0.3"));
    CHECK(!strcmp(pkg_version_text(&p.needs[1].least, v), "0.0.0"));
    CHECK_EQ(p.files, 4);
    size_t at = 0;
    CHECK(pkg_next_file(text, sizeof(text) - 1, &at, &f));
    CHECK(!strcmp(f.path, "apps/foil/a b.lua"));
    CHECK_MEM(f.sha256, "\x9f\x86\xd0\x81", 4);
    CHECK(pkg_next_file(text, sizeof(text) - 1, &at, &f) && pkg_next_file(text, sizeof(text) - 1, &at, &f));
    CHECK(pkg_next_file(text, sizeof(text) - 1, &at, &f) && !strcmp(f.path, "man/foil.txt"));
    CHECK(!pkg_next_file(text, sizeof(text) - 1, &at, &f));
}

TEST(lines_refused) {
    WHY("", "PKG is cut short");
    WHY("name: foil\n", "PKG is cut short");
    WHY(HEAD, "no files");
    WHY("version: 1\nname: foil\n" ONE, "the first line isn't the name");
    WHY("name: foil\n" ONE, "the second line isn't the version");
    WHY("name: Foil\nversion: 1\n" ONE, "bad name");
    WHY("name: ../x\nversion: 1\n" ONE, "bad name");
    WHY("name: a23456789012345678901234567890123\nversion: 1\n", "bad name");
    WHY(HEAD "run: rm\n" ONE, "unknown line");
    WHY(HEAD "\n" ONE, "unknown line");
    WHY(HEAD "about: a\nabout: b\n" ONE, "a key given twice");
    WHY(HEAD "about: \x1b[2J\n" ONE, "control character");
    WHY(HEAD "about: a\r\n" ONE, "control character");
    WHY(HEAD "board: pico\n" ONE, "unknown board");
    pkg_t p;
    unsigned line;
    CHECK(pkg_read(HEAD "x\n", strlen(HEAD "x\n"), &p, &line) != NULL);
    CHECK_EQ(line, 3);
    char *big = malloc(PKG_TEXT_MAX + 1);
    memset(big, 'a', PKG_TEXT_MAX + 1);
    CHECK(!strcmp(pkg_read(big, PKG_TEXT_MAX + 1, &p, &line), "PKG is too long"));
    free(big);
}

TEST(needs_refused) {
    WHY(HEAD "needs: foil\n" ONE, "needs itself");
    WHY(HEAD "needs: tui, tui >= 1\n" ONE, "a need given twice");
    WHY(HEAD "needs: tui,geom\n" ONE, "bad needs");
    WHY(HEAD "needs: tui, \n" ONE, "bad needs");
    WHY(HEAD "needs: tui > 1\n" ONE, "bad needs");
    WHY(HEAD "needs: tui >= \n" ONE, "bad needs");
    WHY(HEAD "needs: tui >= 1.x\n" ONE, "bad needs");
    WHY(HEAD "needs: a, b, c, d, e, f, g, h\n" ONE, "");
    WHY(HEAD "needs: a, b, c, d, e, f, g, h, i\n" ONE, "too many needs");
}

TEST(files_refused) {
#define F(path) HEAD "file: " H0 " " path "\n"
    WHY(F("apps/foil/x/y.lua"), "");
    WHY(F("apps/foil/../geom/x"), "unsafe path");
    WHY(F("lib/libfoil.so.1"), "a shared library in a package whose name doesn't begin with 'lib'");
    WHY(F("apps/foil//x"), "unsafe path");
    WHY(F("apps/foil/"), "unsafe path");
    WHY(F("/apps/foil/x"), "unsafe path");
    WHY(F("bin/.."), "unsafe path");
    WHY(F("apps/foils/x"), "a file outside the package's places");
    WHY(F("apps/foil"), "a file outside the package's places");
    WHY(F("conf/pkg/keys"), "a file outside the package's places");
    WHY(F("bin/a/b"), "not a name that can be typed");
    WHY(F("bin/-x"), "not a name that can be typed");
    WHY(F("man/foil"), "not a manual page's name");
    WHY(F("man/Foil.txt"), "not a manual page's name");
    WHY(F("man/a/b.txt"), "not a manual page's name");
    WHY(F("sys/man/foil.txt"), "");
    WHY(F("sys/man/foil"), "not a manual page's name");
    WHY(F("sys/man/a/b.txt"), "not a manual page's name");
    WHY(F("sys/man/../bin/native"), "unsafe path");
    WHY(F("sys/man"), "a file outside the package's places");
    WHY(F("sys/bin/native"), "a file outside the package's places");
    WHY(F("sys/owners"), "a file outside the package's places");
    WHY(F("apps/foil/PKG"), "PKG lists itself");
    WHY(F("apps/foil/PKG.sig"), "PKG lists itself");
#define L(name, file) "name: " name "\nversion: 1\nfile: " H0 " " file "\n"
    WHY(L("libc", "lib/libc.so.1"), "");
    WHY(L("libc", "lib/x86-64_2.so.10"), "");
    WHY(L("libc", "lib/abcdefghijklmnopqrstuvwxyz.so.1"), "");
    WHY(L("libc", "lib/abcdefghijklmnopqrstuvwxyza.so.1"), "not a shared library's name");
    WHY(L("libc", "lib/libc.so"), "");
    WHY(L("libc", "lib/abcdefghijklmnopqrstuvwxyzab.so"), "");
    WHY(L("libc", "lib/abcdefghijklmnopqrstuvwxyzabc.so"), "not a shared library's name");
    WHY(L("libc", "lib/.so"), "not a shared library's name");
    WHY(F("tab/foil"), "");
    WHY(F("tab/.foil"), "not a name that can be typed");
    WHY(F("tab/a/b"), "not a name that can be typed");
    WHY(F("tab/foil\nfile: " H0 " tab/a b"), "not a name that can be typed");
    WHY(F("include/foil.h"), "");
    WHY(F("include/sys/a+b-c_1.H"), "");
    WHY(F("include/"), "unsafe path");
    WHY(F("include/../x"), "unsafe path");
    WHY(F("include/.x"), "not a header's name");
    WHY(F("include/sys/.x"), "not a header's name");
    WHY(F("include/-x"), "not a header's name");
    WHY(F("include/a b.h"), "not a header's name");
    WHY(F("include/a~"), "not a header's name");
    WHY(L("libc", "lib/libc.so."), "not a shared library's name");
    WHY(L("libc", "lib/libc.so.0"), "not a shared library's name");
    WHY(L("libc", "lib/libc.so.01"), "not a shared library's name");
    WHY(L("libc", "lib/libc.so.1.2"), "not a shared library's name");
    WHY(L("libc", "lib/Libc.so.1"), "not a shared library's name");
    WHY(L("libc", "lib/.so.1"), "not a shared library's name");
    WHY(L("libc", "lib/a/libc.so.1"), "not a shared library's name");
    WHY(L("libc", "lib/../libc.so.1"), "unsafe path");
    WHY(L("libc", "apps/libc/x"), "a name with 'lib' in front is for a package with a shared library");
    WHY(HEAD ONE ONE, "files not in order");
    WHY(HEAD "file: " H0 " bin/foil\n" ONE, "files not in order");
    WHY(HEAD "file: 00 apps/foil/x\n", "bad file line");
    WHY(HEAD "file: G" H0 " apps/foil/x\n", "bad file line");
    char text[600] = HEAD "file: " H0 " apps/foil/";
    memset(text + strlen(text), 'x', PKG_PATH_MAX - 10);
    CHECK(!strcmp(why(text), ""));
    text[strlen(text)] = 'x';
    CHECK(!strcmp(why(text), "path too long"));
}

static const char *offers_why(const char *text, unsigned *n, unsigned *line) {
    static pkg_offer_t o;
    const char *w;
    *n = *line = 0;
    for (size_t at = 0; pkg_next_offer(text, strlen(text), &at, line, &o, &w);)
        ++*n;
    return w ? w : "";
}
#define OFFERS(text, count, expected) \
    CHECK(!strcmp(offers_why(text, &n, &line), expected)); CHECK_EQ(n, count)
#define END "archive: foil-1.2.tgz\nsize: 1234\n"

TEST(the_index) {
    static const char text[] = "\n" HEAD "about: x\nneeds: tui\nboard: psram\n" END "\n\nname: tui\nversion: 3\n"
        "size: 5\narchive: tui_3.tgz\n";
    pkg_offer_t o;
    unsigned n, line = 0;
    size_t at = 0;
    const char *w;
    CHECK(pkg_next_offer(text, sizeof(text) - 1, &at, &line, &o, &w) && !w);
    CHECK(!strcmp(o.pkg.name, "foil") && o.pkg.psram && o.pkg.needs_n == 1 && !strcmp(o.pkg.about, "x"));
    CHECK(!strcmp(o.archive, "foil-1.2.tgz"));
    CHECK_EQ(o.size, 1234);
    CHECK(pkg_next_offer(text, sizeof(text) - 1, &at, &line, &o, &w) && !strcmp(o.pkg.name, "tui"));
    CHECK(!o.pkg.psram && !o.pkg.needs_n && o.size == 5);
    CHECK(!pkg_next_offer(text, sizeof(text) - 1, &at, &line, &o, &w) && !w);
    OFFERS("", 0, "");
    OFFERS("\n\n", 0, "");
    OFFERS(HEAD END HEAD END, 0, "unknown line");       // no empty line between them
    CHECK_EQ(line, 5);
    OFFERS(HEAD END "\n" HEAD "size: 1\n", 1, "no archive or no size");
    OFFERS(HEAD "archive: a.tgz\n", 0, "no archive or no size");
    OFFERS(HEAD ONE END, 0, "unknown line");
    OFFERS("version: 1\n", 0, "the first line isn't the name");
    OFFERS(HEAD "archive: ../a.tgz\n", 0, "bad archive name");
    OFFERS(HEAD "archive: .a.tgz\n", 0, "bad archive name");
    OFFERS(HEAD "archive: a.tar\n", 0, "bad archive name");
    OFFERS(HEAD "archive: a b.tgz\n", 0, "bad archive name");
    OFFERS(HEAD "archive: .tgz\n", 0, "bad archive name");
    OFFERS(HEAD END "archive: a.tgz\n", 0, "a key given twice");
    OFFERS(HEAD END "size: 3\n", 0, "a key given twice");
    OFFERS(HEAD "size: 0\n", 0, "bad size");
    OFFERS(HEAD "size: -1\n", 0, "bad size");
    OFFERS(HEAD "size: 4294967297\n", 0, "bad size");
}

TEST(versions) {
    pkg_version_t a, b;
    static const char *const bad[] = {"", "1.", ".1", "1..2", "1.2.3.4", "01", "1.02", "65536", "-1", "1a", " 1",
                                      "99999999999999999999"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!pkg_version_read(bad[i], strlen(bad[i]), &a));
#define CMP(x, y) (pkg_version_read(x, strlen(x), &a) && pkg_version_read(y, strlen(y), &b) ? pkg_version_cmp(&a, &b) : 9)
    CHECK_EQ(CMP("1.10", "1.9"), 1);
    CHECK_EQ(CMP("1", "1.0.0"), 0);
    CHECK_EQ(CMP("1.2.3", "1.2.4"), -1);
    CHECK_EQ(CMP("2", "1.65535.65535"), 1);
}

// --- plans ---------------------------------------------------------------------------------------

static pkg_t made[PKG_PLAN_MAX + 1];
static pkg_item_t items[PKG_PLAN_MAX + 1];
static size_t n_items;
static char said[512];

static void add(pkg_state_t state, const char *name, const char *version, const char *needs) {
    char text[400];
    unsigned line;
    snprintf(text, sizeof(text), "name: %s\nversion: %s\n%s%s%sfile: " H0 " bin/x\n", name, version,
             *needs ? "needs: " : "", needs, *needs ? "\n" : "");
    CHECK(!pkg_read(text, strlen(text), &made[n_items], &line));
    items[n_items] = (pkg_item_t){&made[n_items], state};
    n_items++;
}

static void note(void *ctx, const pkg_fault_t *f) {
    static const char *const kinds[] = {"missing", "old", "circle", "twice", "many"};
    (void)ctx;
    size_t at = strlen(said);
    snprintf(said + at, sizeof(said) - at, "%s %s %s;", kinds[f->kind], f->who ? f->who->name : "-",
             f->need ? f->need->name : "-");
}

// The names in order, or the faults; the items are forgotten.
static const char *plan(void) {
    size_t order[PKG_PLAN_MAX + 1], n;
    said[0] = '\0';
    unsigned faults = pkg_plan(items, n_items, order, &n, note, NULL);
    if (!faults)
        for (size_t i = 0; i < n; i++)
            strcat(strcat(said, items[order[i]].pkg->name), " ");
    else
        CHECK_EQ(n, 0);
    n_items = 0;
    return said;
}
#define PLAN(expected) CHECK(!strcmp(plan(), expected))

TEST(what_is_needed_comes_first) {
    add(PKG_COMING, "geom", "1", "tui, foil");
    add(PKG_COMING, "foil", "1", "airfoils >= 1.0");
    add(PKG_COMING, "airfoils", "1", "");
    add(PKG_THERE, "tui", "1", "");
    PLAN("airfoils foil geom ");
}

TEST(needs_not_met) {
    add(PKG_COMING, "geom", "1", "tui >= 2, foil");
    add(PKG_THERE, "tui", "1.9", "");
    PLAN("old geom tui;missing geom foil;");
    // The one to come counts, not the one it replaces.
    add(PKG_COMING, "geom", "1", "tui >= 2");
    add(PKG_THERE, "tui", "1.9", "");
    add(PKG_COMING, "tui", "2", "");
    PLAN("tui geom ");
    // Going back to an older one that an installed package can't use.
    add(PKG_THERE, "geom", "1", "tui >= 2");
    add(PKG_THERE, "tui", "2", "");
    add(PKG_COMING, "tui", "1", "");
    PLAN("old geom tui;");
}

TEST(removals) {
    add(PKG_THERE, "web", "1", "tui");
    add(PKG_GOING, "tui", "1", "");
    PLAN("missing web tui;");
    add(PKG_GOING, "web", "1", "tui");
    add(PKG_GOING, "tui", "1", "");
    PLAN("");
    // What was broken before is in nobody's way.
    add(PKG_THERE, "web", "1", "tui");
    add(PKG_THERE, "vlm", "1", "geom");
    add(PKG_GOING, "geom", "1", "");
    add(PKG_COMING, "foil", "1", "");
    PLAN("missing vlm geom;");
    add(PKG_THERE, "web", "1", "tui");
    add(PKG_COMING, "foil", "1", "");
    PLAN("foil ");
}

TEST(circles_and_doubles) {
    add(PKG_COMING, "a", "1", "b");
    add(PKG_COMING, "b", "1", "a");
    add(PKG_COMING, "c", "1", "");
    PLAN("circle a -;circle b -;");
    add(PKG_COMING, "a", "1", "");
    add(PKG_COMING, "a", "2", "");
    PLAN("twice a -;");
    for (unsigned i = 0; i <= PKG_PLAN_MAX; i++)
        add(PKG_COMING, "a", "1", "");
    PLAN("many - -;");
}

// --- signatures ----------------------------------------------------------------------------------

static const char signed_text[] = "name: tui\nversion: 1.0\nfile: " H0 " apps/tui/tui.lua\n";
static const char sig_good[] =
    "-----BEGIN SSH SIGNATURE-----\n"
    "U1NIU0lHAAAAAQAAADMAAAALc3NoLWVkMjU1MTkAAAAgoCMlbzpBu7T8T+M3QKKcOkjOEq\n"
    "Z0rFIOQjFHZec0ydUAAAALc29zLXBhY2thZ2UAAAAAAAAABnNoYTUxMgAAAFMAAAALc3No\n"
    "LWVkMjU1MTkAAABAuKX92P9j/NdFfSizra6Im+FFbwuD1ffOGJoS5sl33ysFQoi1tCf4In\n"
    "HiI13jKCE4+iqY/tCh7uN6IMDrEyJ4Ag==\n"
    "-----END SSH SIGNATURE-----\n";
static const char sig_git[] =                   // made with -n git
    "-----BEGIN SSH SIGNATURE-----\n"
    "U1NIU0lHAAAAAQAAADMAAAALc3NoLWVkMjU1MTkAAAAgoCMlbzpBu7T8T+M3QKKcOkjOEq\n"
    "Z0rFIOQjFHZec0ydUAAAADZ2l0AAAAAAAAAAZzaGE1MTIAAABTAAAAC3NzaC1lZDI1NTE5\n"
    "AAAAQPTFRtosm0lQRwvtHCydgEN2vhN8j8zo4ocGZOGDPAdhmMSO+GTE9eFP2ZMPs2zx/v\n"
    "FGAzkKdXNnYbq+6Va8sgE=\n"
    "-----END SSH SIGNATURE-----\n";
static const char sig_ecdsa[] =
    "-----BEGIN SSH SIGNATURE-----\n"
    "U1NIU0lHAAAAAQAAAGgAAAATZWNkc2Etc2hhMi1uaXN0cDI1NgAAAAhuaXN0cDI1NgAAAE\n"
    "EEOndilIGGxEeotlP1gLFqkbUfm/T1WO1UKMfI+hkN59TR+LB9te/MwBZXFkc5ARbOQBta\n"
    "2rGbM2FuzQg/Rs1eugAAAAtzb3MtcGFja2FnZQAAAAAAAAAGc2hhNTEyAAAAYwAAABNlY2\n"
    "RzYS1zaGEyLW5pc3RwMjU2AAAASAAAACA66L6f6ZC+e+fHwcgJc609oPBpQK6Kv0qCRnCt\n"
    "Jbh4gAAAACB1tvKmiiPzX1neHBspw+9PsFXvoOyAPEzAGKaMoxlAww==\n"
    "-----END SSH SIGNATURE-----\n";
static const char sig_sha256[] =                // -O hashalg=sha256
    "-----BEGIN SSH SIGNATURE-----\n"
    "U1NIU0lHAAAAAQAAADMAAAALc3NoLWVkMjU1MTkAAAAgoCMlbzpBu7T8T+M3QKKcOkjOEq\n"
    "Z0rFIOQjFHZec0ydUAAAALc29zLXBhY2thZ2UAAAAAAAAABnNoYTI1NgAAAFMAAAALc3No\n"
    "LWVkMjU1MTkAAABAMAzGFzg7XQfbHi5Is2TPqRp1sZlFMpy97kw8b9EZIEHHJK+sTRk/xU\n"
    "0MZspXM7hU/+P2vpXO0xMQOU38w+mjBQ==\n"
    "-----END SSH SIGNATURE-----\n";
static const char keys[] =
    "# who may sign\n\nssh-rsa AAAA x\n"
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFsEhb0rG4W7CuSh4Q+kPvd9f8LUHWrMsshPSa0kOluF other\n"
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIKAjJW86Qbu0/E/jN0CinDpIzhKmdKxSDkIxR2XnNMnV sos test key\n";

static const char *read_sig(const char *text, sshsig_t *s) {
    const char *w = sshsig_read(text, strlen(text), "sos-package", s);
    return w ? w : "";
}

TEST(a_signature_of_openssh) {
    sshsig_t s;
    sshsig_key_t k;
    CHECK(!strcmp(read_sig(sig_good, &s), ""));
    CHECK(sshsig_good(&s, "sos-package", signed_text, sizeof(signed_text) - 1));
    CHECK(!sshsig_good(&s, "git", signed_text, sizeof(signed_text) - 1));
    CHECK(!sshsig_good(&s, "sos-package", signed_text, sizeof(signed_text) - 2));
    CHECK(sshsig_trusted(keys, sizeof(keys) - 1, s.key, &k));
    CHECK(!strcmp(k.name, "sos test key"));
    CHECK_EQ(k.line, 5);
    sshsig_t bad = s;
    bad.sig[5] ^= 1;
    CHECK(!sshsig_good(&bad, "sos-package", signed_text, sizeof(signed_text) - 1));
    // Another key in its place: neither good nor, changed, trusted.
    bad = s;
    bad.key[0] ^= 1;
    CHECK(!sshsig_good(&bad, "sos-package", signed_text, sizeof(signed_text) - 1));
    CHECK(!sshsig_trusted(keys, sizeof(keys) - 1, bad.key, &k));
    CHECK(!sshsig_trusted("", 0, s.key, &k));
}

TEST(signatures_refused) {
    sshsig_t s;
    CHECK(!strcmp(read_sig(sig_git, &s), "signed for another use"));
    CHECK(!strcmp(read_sig(sig_ecdsa, &s), "not signed with an Ed25519 key"));
    CHECK(!strcmp(read_sig(sig_sha256, &s), "not signed with SHA-512"));
    CHECK(!strcmp(read_sig("", &s), "not an SSH signature"));
    // Cut anywhere, it is refused, but for its last newline.
    char *cut = malloc(sizeof(sig_good));
    for (size_t n = 0; n < sizeof(sig_good) - 2; n++) {
        memcpy(cut, sig_good, n);
        CHECK(sshsig_read(cut, n, "sos-package", &s) != NULL);
    }
    free(cut);
}

TEST(the_keys_file) {
    size_t at = 0;
    sshsig_key_t k = {0};
    CHECK(sshsig_next_key(keys, sizeof(keys) - 1, &at, &k));
    CHECK(!k.ok);
    CHECK_EQ(k.line, 3);
    CHECK(sshsig_next_key(keys, sizeof(keys) - 1, &at, &k) && k.ok && !strcmp(k.name, "other"));
    CHECK(sshsig_next_key(keys, sizeof(keys) - 1, &at, &k) && k.ok);
    CHECK(!sshsig_next_key(keys, sizeof(keys) - 1, &at, &k));
}

// --- PKG.in --------------------------------------------------------------------------------------

static pkgrecipe_t recipe;

static const char *recipe_why(const char *text) {
    unsigned line;
    const char *w = pkgrecipe_read(text, strlen(text), &recipe, &line);
    return w ? w : "";
}
#define RECIPE(text, expected) CHECK(!strcmp(recipe_why(text), expected))

TEST(a_recipe) {
    char head[PKGRECIPE_HEAD], word[PKG_PATH_MAX + 1];
    // PKG's own lines come out in PKG's order, whatever theirs is.
    RECIPE("board: psram\nname: foil\nneeds: files, tui >= 1.2\nversion: 1.2\nabout: a: b\n"
           "files: *.lua ex*/*.json   old/?.txt\nnot: bench.lua ex/no.json\n", "");
    size_t n = pkgrecipe_head(&recipe, head);
    static const char want[] = "name: foil\nversion: 1.2\nabout: a: b\nneeds: files, tui >= 1.2\nboard: psram\n";
    CHECK(n == sizeof(want) - 1 && !memcmp(head, want, n));
    CHECK(!strcmp(recipe.version, "1.2") && recipe.pkg.needs_n == 2 && !recipe.programs && !recipe.licences);
    CHECK_EQ(pkgrecipe_takes(&recipe, "a.lua"), RECIPE_APP);
    CHECK_EQ(pkgrecipe_takes(&recipe, "sub/a.lua"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "ex1/a.json"), RECIPE_APP);
    CHECK_EQ(pkgrecipe_takes(&recipe, "ex1/b/a.json"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "bin/foil"), RECIPE_PLACE);
    CHECK_EQ(pkgrecipe_takes(&recipe, "bin/.swp"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "bin/sub/foil"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "man/foil.txt"), RECIPE_PLACE);
    CHECK_EQ(pkgrecipe_takes(&recipe, "tab/foil"), RECIPE_PLACE);
    CHECK_EQ(pkgrecipe_takes(&recipe, "tab/.swp"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "tab/sub/foil"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "include/foil.h"), RECIPE_PLACE);
    CHECK_EQ(pkgrecipe_takes(&recipe, "include/foil/more.h"), RECIPE_PLACE);
    CHECK_EQ(pkgrecipe_takes(&recipe, "include/foil/.swp"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "src/include/foil.h"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "PKG.in"), RECIPE_LEFT);
    CHECK(pkgrecipe_unmet(&recipe, word) && !strcmp(word, "old/?.txt"));
    CHECK_EQ(pkgrecipe_takes(&recipe, "old/x.txt"), RECIPE_APP);
    CHECK(pkgrecipe_unmet(&recipe, word) && !strcmp(word, "bench.lua"));
    CHECK_EQ(pkgrecipe_takes(&recipe, "bench.lua"), RECIPE_LEFT);
    CHECK_EQ(pkgrecipe_takes(&recipe, "ex/no.json"), RECIPE_LEFT);
    CHECK(!pkgrecipe_unmet(&recipe, word));
    RECIPE("name: tetris\nversion: 1.0.0\nbin: tetris sdk/out/tetris\ntree: sdk/out/card/licences\n"
           "source: apps/tetris=. LICENSE\nsource-with: cc", "");
    CHECK(recipe.programs == 1 && !strcmp(recipe.program[0], "tetris") && recipe.licences && !recipe.build_n);
    RECIPE("name: foil\nversion: 1\nbuild-needs: cc >= 1.4, libscreen\nneeds: libc\n", "");
    CHECK(recipe.build_n == 2 && !strcmp(recipe.build[0].name, "cc") && recipe.build[0].least.part[1] == 4);
    CHECK(!strcmp(recipe.build[1].name, "libscreen") && recipe.pkg.needs_n == 1);
    n = pkgrecipe_head(&recipe, head);
    CHECK(!memmem(head, n, "build", 5));        // PKG doesn't say it: who installs the package needs none of that
}

TEST(recipes_refused) {
    RECIPE("", "no name or no version");
    RECIPE("name: foil\n", "no name or no version");
    RECIPE("name: Foil\nversion: 1\n", "bad name");
    RECIPE("name: foil\nversion: 01\n", "bad version");
    RECIPE("name: foil\nversion: 1\nneeds: foil\n", "needs itself");
    RECIPE("name: foil\nversion: 1\nboard: big\n", "unknown board");
    RECIPE("name: foil\nversion: 1\nbuild-needs: cc > 1\n", "bad build-needs");
    RECIPE("name: foil\nversion: 1\nbuild-needs: foil\n", "bad build-needs");
    RECIPE("name: foil\nversion: 1\nbuild-needs: cc, cc\n", "bad build-needs");
    RECIPE("name: foil\nversion: 1\ninclude: sdk/x\n",
           "only a build on a computer has this line: headers in the directory include/ are taken without it");
    RECIPE("name: foil\nversion: 1\n\n", "unknown line");
    RECIPE("name: foil\nversion: 1\nfile: a\n", "unknown line");
    RECIPE("name: foil\nversion: 1\nfiles:a\n", "unknown line");
    RECIPE("name: foil\nversion: 1\nfiles: \n", "nothing behind the key");
    RECIPE("name: foil\nversion: 1\nfiles: a\nfiles: b\n", "a key given twice");
    RECIPE("name: foil\nversion: 1\r\n", "control character");
    RECIPE("name: foil\nversion: 1\nfiles: [ab].lua\n", "a pattern has only '*' and '?'");
    RECIPE("name: foil\nversion: 1\nfiles: *\nnot: *.c\n", "'not' takes names, without wildcards");
    RECIPE("name: foil\nversion: 1\nbin: -x a\n", "bin: not a name that can be typed");
    RECIPE("name: foil\nversion: 1\nbin: x\n", "bin: not a name and a file");
    RECIPE("name: libfoil\nversion: 1\n", "a name with 'lib' in front is for a package with a shared library");
    RECIPE("name: foil\nversion: 1\nbin: x a b\n", "bin: not a name and a file");
    RECIPE("name: foil\nversion: 1\nbin: x a -y b\n", "bin: not a name that can be typed");
    RECIPE("name: foil\nversion: 1\nbin: x a x b\n", "bin: the same name twice");
    RECIPE("name: foil\nversion: 1\nbin: x a y b z c w d v e u f\n", "bin: more than five programs");
    RECIPE("name: foil\nversion: 1\nbin: x a y b y c\n", "bin: the same name twice");
    static const char two[] = "name: cc\nversion: 1\nbin: cc sdk/out/cc  cc.static sdk/out/cc.static\n";
    unsigned line;
    CHECK(!pkgrecipe_read(two, sizeof two - 1, &recipe, &line));
    CHECK(recipe.programs == 2 && !strcmp(recipe.program[0], "cc") && !strcmp(recipe.program[1], "cc.static"));
    RECIPE("name: foil\nversion: 1\ntree: sdk/out/card/var/cc\n",
           "its tree is made by a build on a computer: pack it there");
    char big[PKGRECIPE_MAX + 2];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    RECIPE(big, "too long");
    int n = snprintf(big, sizeof(big), "name: foil\nversion: 1\nfiles:");
    for (unsigned i = 0; i <= PKGRECIPE_WORDS; i++)
        n += snprintf(big + n, sizeof(big) - (size_t)n, " a");
    RECIPE(big, "too many patterns");
    n = snprintf(big, sizeof(big), "name: foil\nversion: 1\nfiles: ");
    memset(big + n, 'a', PKG_PATH_MAX + 1);
    big[n + PKG_PATH_MAX + 1] = '\0';
    RECIPE(big, "a path too long");
}

// --- keys and signatures made here ---------------------------------------------------------------

static const uint8_t key_seed[32] = "a seed for this test, not a key";
static const uint8_t key_salt[OPENSSHKEY_SALT] = "salt for a test";
static const uint8_t key_kdf[OPENSSHKEY_KDF] = "what a passphrase would have been made into ...";
static uint8_t key_pub[32];

// A key file made here: the repository holds none (tools/lint-keys.sh).
static size_t make_ssh_key(const char *name, char text[OPENSSHKEY_TEXT_MAX]) {
    ed25519_key key;
    CHECK(wc_ed25519_init(&key) == 0 && wc_ed25519_import_private_only(key_seed, 32, &key) == 0 &&
          wc_ed25519_make_public(&key, key_pub, 32) == 0);
    wc_ed25519_free(&key);
    return opensshkey_write(key_seed, key_pub, name, key_salt, 0x01020304, key_kdf, text);
}

static void armored(const uint8_t *blob, size_t n, char text[OPENSSHKEY_TEXT_MAX]) {
    size_t at = (size_t)sprintf(text, "-----BEGIN OPENSSH PRIVATE KEY-----\n");
    word32 b64 = (word32)(OPENSSHKEY_TEXT_MAX - at - 40);
    CHECK_EQ(Base64_Encode_NoNl(blob, (word32)n, (byte *)text + at, &b64), 0);
    strcpy(text + at + b64, "\n-----END OPENSSH PRIVATE KEY-----\n");
}

static size_t unarmored(const char *text, size_t len, uint8_t blob[OPENSSHKEY_TEXT_MAX]) {
    const char *from = memchr(text, '\n', len);
    const char *to = memmem(text, len, "\n-----END", 9);
    word32 n = OPENSSHKEY_TEXT_MAX;
    CHECK(from && to && Base64_Decode((const byte *)from + 1, (word32)(to - from), blob, &n) == 0);
    return n;
}

// bcrypt_pbkdf's published answer (OpenBSD's regress/lib/libutil/bcrypt_pbkdf), and that no byte is lost between blocks.
TEST(the_key_of_a_passphrase) {
    static const uint8_t want[32] = {0x5b, 0xbf, 0x0c, 0xc2, 0x93, 0x58, 0x7f, 0x1c, 0x36, 0x35, 0x55,
                                     0x5c, 0x27, 0x79, 0x65, 0x98, 0xd4, 0x7e, 0x57, 0x90, 0x71, 0xbf,
                                     0x42, 0x7e, 0x9d, 0x8f, 0xbe, 0x84, 0x2a, 0xba, 0x34, 0xd9};
    static bcryptkdf_t k;
    bool failed;
    CHECK(bcryptkdf_start(&k, "password", 8, (const uint8_t *)"salt", 4, 4, 32));
    while (bcryptkdf_step(&k, &failed))
        ;
    CHECK(!failed && !memcmp(k.out, want, 32));
    CHECK(bcryptkdf_start(&k, "password", 8, (const uint8_t *)"salt", 4, 4, 64));
    while (bcryptkdf_step(&k, &failed))
        ;
    for (unsigned i = 0; i < 32; i++)
        CHECK_EQ(k.out[2 * i], want[i]);        // the first block's bytes, every second one
    CHECK(!bcryptkdf_start(&k, "", 0, (const uint8_t *)"salt", 4, 4, 32));
    CHECK(!bcryptkdf_start(&k, "p", 1, (const uint8_t *)"", 0, 4, 32));
    CHECK(!bcryptkdf_start(&k, "p", 1, (const uint8_t *)"salt", 4, 0, 32));
    CHECK(!bcryptkdf_start(&k, "p", 1, (const uint8_t *)"salt", 4, 1, BCRYPTKDF_OUT_MAX + 1));
}

// ssh-keygen's own files are read in tests/pkg-packed.sh, and it reads the ones written here.
TEST(an_openssh_key_is_read_and_written) {
    opensshkey_t k;
    uint8_t seed[32];
    char name[OPENSSHKEY_NAME_MAX + 1], text[OPENSSHKEY_TEXT_MAX], line[OPENSSHKEY_PUBLIC_MAX];
    // Names of every length: the padding, and the lines.
    for (size_t n = 0; n <= OPENSSHKEY_NAME_MAX + 1; n++) {
        char long_name[OPENSSHKEY_NAME_MAX + 2];
        memset(long_name, 'x', n);
        long_name[n] = '\0';
        size_t len = make_ssh_key(long_name, text);
        CHECK((len != 0) == (n <= OPENSSHKEY_NAME_MAX));
        if (!len)
            continue;
        CHECK(len == strlen(text) && !opensshkey_read(text, len, &k) && k.rounds == OPENSSHKEY_ROUNDS);
        CHECK(!opensshkey_open(&k, key_kdf, seed, name) && !strcmp(name, long_name));
        CHECK(!memcmp(seed, key_seed, 32) && !memcmp(k.pub, key_pub, 32) && !memcmp(k.salt, key_salt, 16));
        len = opensshkey_public(k.pub, name, line);
        sshsig_key_t back = {0};
        size_t at = 0;
        CHECK(len == strlen(line) && sshsig_next_key(line, len, &at, &back) && back.ok);
        CHECK(!memcmp(back.key, key_pub, 32) && !strcmp(back.name, long_name));
    }
}

TEST(an_openssh_key_that_is_refused) {
    opensshkey_t k, bad;
    uint8_t kdf[OPENSSHKEY_KDF], seed[32], none[32] = {0};
    char name[OPENSSHKEY_NAME_MAX + 1], key[OPENSSHKEY_TEXT_MAX], text[OPENSSHKEY_TEXT_MAX];
    size_t len = make_ssh_key("a name", key);
    CHECK(len && !opensshkey_read(key, len, &k));
    memcpy(kdf, key_kdf, sizeof(kdf));
    kdf[0] ^= 1;
    const char *why = opensshkey_open(&k, kdf, seed, name);
    CHECK(why && !strcmp(why, "wrong passphrase") && !memcmp(seed, none, 32) && !name[0]);
    // Cut anywhere (but for the end of the last line), or a bit changed: refused, or the same key under another name.
    for (size_t n = 0; n + 1 < len; n++)
        CHECK(opensshkey_read(key, n, &bad) != NULL);
    for (size_t i = 0; i < 8 * len; i++) {
        memcpy(text, key, len);
        text[i / 8] = (char)(text[i / 8] ^ 1 << i % 8);
        if (!opensshkey_read(text, len, &bad) && !opensshkey_open(&bad, key_kdf, seed, name))
            CHECK(!memcmp(bad.pub, key_pub, 32));
    }
    // Other keys and ciphers, and what a passphrase may cost: the same file with bytes of its blob changed.
    static const struct {
        const char *find, *put, *says;
        size_t n;
    } other[] = {
        {"aes256-ctr", "aes256-cbc", "another way", 10}, {"bcrypt", "scrypt", "another way", 6},
        {"ssh-ed25519", "ssh-ed25518", "not an Ed25519", 11}, {"\0\0\0\x20\0\0\0\1", "\0\0\3\xe9\0\0\0\1", "too many rounds", 8},
        {"\0\0\0\x20\0\0\0\1", "\0\0\0\0\0\0\0\1", "not an OpenSSH", 8},
        {"\0\0\0\x20\0\0\0\1", "\0\0\0\x20\0\0\0\2", "not an OpenSSH", 8},
        {"\0\0\0\x20\0\0\0\1", "\0\0\3\xe8\0\0\0\1", NULL, 8},     // 1000 rounds: the most
    };
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        uint8_t blob[OPENSSHKEY_TEXT_MAX];
        size_t n = unarmored(key, len, blob);
        uint8_t *at = memmem(blob, n, other[i].find, other[i].n);
        CHECK(at != NULL);
        if (!at)
            continue;
        memcpy(at, other[i].put, other[i].n);
        armored(blob, n, text);
        why = opensshkey_read(text, strlen(text), &bad);
        CHECK(other[i].says ? why && strstr(why, other[i].says) : !why);
    }
    // One without a passphrase, as far as that can be seen.
    static const uint8_t plain[] = "openssh-key-v1\0\0\0\0\4none\0\0\0\4none\0\0\0\0\0\0\0\1\0\0\0\x33"
                                   "\0\0\0\x0bssh-ed25519\0\0\0\x20" "0123456789abcdef0123456789abcdef" "\0\0\0\0";
    armored(plain, sizeof(plain) - 1, text);
    why = opensshkey_read(text, strlen(text), &k);
    CHECK(why && strstr(why, "no passphrase"));
}

TEST(a_signature_made_here) {
    char sig[SSHSIG_TEXT_MAX], text[OPENSSHKEY_TEXT_MAX];
    static const char msg[] = "name: hello\n";
    CHECK(make_ssh_key("", text) != 0);         // key_pub
    size_t n = sshsig_make(key_seed, key_pub, "sos-package", msg, strlen(msg), sig);
    CHECK(n && n == strlen(sig));
    sshsig_t s;
    CHECK(sshsig_read(sig, n, "sos-package", &s) == NULL && !memcmp(s.key, key_pub, 32));
    CHECK(sshsig_good(&s, "sos-package", msg, strlen(msg)));
    CHECK(!sshsig_good(&s, "sos-package", msg, strlen(msg) - 1));
    CHECK(sshsig_read(sig, n, "file", &s) != NULL);
}

TEST_MAIN(RUN(names_that_only_sos_has); RUN(a_recipe); RUN(recipes_refused); RUN(a_whole_file); RUN(lines_refused); RUN(needs_refused); RUN(files_refused); RUN(the_index); RUN(versions);
          RUN(what_is_needed_comes_first); RUN(needs_not_met); RUN(removals); RUN(circles_and_doubles);
          RUN(a_signature_of_openssh); RUN(signatures_refused); RUN(the_keys_file); RUN(the_key_of_a_passphrase); RUN(an_openssh_key_is_read_and_written);
          RUN(an_openssh_key_that_is_refused); RUN(a_signature_made_here);)
