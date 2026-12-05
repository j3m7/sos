// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/path.c: resolving and joining the file commands' paths.

#include "files/path.h"
#include "test.h"

static char out[64];

#define CHECK_RESOLVE(cwd, path, expected) do {                                             \
        CHECK(path_resolve((cwd), (path), out, sizeof(out)));                               \
        test_checks++;                                                                      \
        if (strcmp(out, (expected)) != 0) {                                                 \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: resolve(\"%s\", \"%s\") = \"%s\", expected \"%s\"\n",    \
                    __FILE__, __LINE__, (cwd), (path), out, (expected));                    \
        }                                                                                   \
    } while (0)

TEST(relative_and_absolute) {
    CHECK_RESOLVE("/", "a", "/a");
    CHECK_RESOLVE("/docs", "a.txt", "/docs/a.txt");
    CHECK_RESOLVE("/docs", "/b", "/b");             // absolute ignores cwd
    CHECK_RESOLVE("/docs/x", "sub/f", "/docs/x/sub/f");
    CHECK_RESOLVE("/", "", "/");
    CHECK_RESOLVE("/docs", "", "/docs");            // empty: the directory itself
}

TEST(dots_and_slashes) {
    CHECK_RESOLVE("/docs", ".", "/docs");
    CHECK_RESOLVE("/docs", "..", "/");
    CHECK_RESOLVE("/a/b/c", "../..", "/a");
    CHECK_RESOLVE("/a/b", "../c/./d/", "/a/c/d");
    CHECK_RESOLVE("/", "..", "/");                  // never above the root
    CHECK_RESOLVE("/a", "../../../x", "/x");
    CHECK_RESOLVE("/", "//a///b//", "/a/b");
    CHECK_RESOLVE("/a", "/..", "/");
    CHECK_RESOLVE("/", "...", "/...");              // a name, not a parent
    CHECK_RESOLVE("/", ".hidden", "/.hidden");
    CHECK_RESOLVE("/ab", "../ab/../cd", "/cd");
}

// '\' separates like '/', as FatFs reads it, so no ".." is left for FatFs to follow: on exFAT,
// where directories have no ".." entry, it would stay put instead (#299).
TEST(backslash_separates) {
    CHECK_RESOLVE("/", "/var/log/..\\x", "/var/x");
    CHECK_RESOLVE("/", "/certs/..\\roots.pem", "/roots.pem");
    CHECK_RESOLVE("/var/log", "..\\x", "/var/x");
    CHECK_RESOLVE("/docs", "\\a\\b", "/a/b");   // a leading '\' is the root
    CHECK_RESOLVE("/docs", "a\\.\\b\\", "/docs/a/b");
    CHECK_RESOLVE("/", "a\\\\b//\\c", "/a/b/c");
    CHECK_RESOLVE("/a/b", "..\\..\\..", "/");
    CHECK_RESOLVE("/", "\\", "/");
}

TEST(too_long_is_refused) {
    char small[8];
    CHECK(path_resolve("/", "abcdef", small, sizeof(small)));     // "/abcdef" + NUL = 8
    CHECK(!strcmp(small, "/abcdef"));
    CHECK(!path_resolve("/", "abcdefg", small, sizeof(small)));
    CHECK(!path_resolve("/abc", "defg", small, sizeof(small)));
    CHECK(path_resolve("/abc", "../defghi", small, sizeof(small)));   // fits after ".."
    CHECK(!path_resolve("/", "a", small, 1));
    char two[2];
    CHECK(path_resolve("/", "..", two, sizeof(two)));
    CHECK(!strcmp(two, "/"));
}

TEST(basename) {
    CHECK(!strcmp(path_basename("/a/b.txt"), "b.txt"));
    CHECK(!strcmp(path_basename("/b"), "b"));
    CHECK(!strcmp(path_basename("/"), ""));
}

TEST(join) {
    CHECK(path_join("/", "a", out, sizeof(out)) && !strcmp(out, "/a"));
    CHECK(path_join("/d", "a", out, sizeof(out)) && !strcmp(out, "/d/a"));
    char small[5];
    CHECK(!path_join("/d", "ab", small, sizeof(small)));          // "/d/ab" + NUL = 6
    CHECK(path_join("/d", "a", small, sizeof(small)) && !strcmp(small, "/d/a"));
    CHECK(path_join("/", "abc", small, sizeof(small)) && !strcmp(small, "/abc"));
}

TEST(protected_dir) {
    CHECK(path_is_protected("/sys"));
    CHECK(path_is_protected("/sys/log/auth.log"));
    CHECK(path_is_protected("/sys/sub/dir/x"));
    CHECK(!path_is_protected("/"));
    CHECK(!path_is_protected("/docs/sys"));       // only the top-level directory
    CHECK(!path_is_protected("/sysx"));
    CHECK(!path_is_protected("/sy"));
    CHECK(!path_is_protected("/sys-old/x"));
    CHECK(!path_is_protected("/x.sys"));
}

TEST(protected_dir_fatfs_aliases) {
    // Names FatFs resolves to the same directory.
    CHECK(path_is_protected("/SYS/x"));           // case-insensitive
    CHECK(path_is_protected("/Sys"));
    CHECK(path_is_protected("/sys./x"));          // trailing dots and spaces are stripped
    CHECK(path_is_protected("/sys ./x"));
    CHECK(path_is_protected("/sys. . ."));
    CHECK(path_is_protected("\\sys\\x"));         // '\' is a separator too
    CHECK(path_is_protected("/sys\\x"));
    CHECK(path_is_protected("//sys//x"));
    CHECK(path_is_protected("/./sys/./x"));
    CHECK(path_is_protected("/docs/../sys/x"));   // ".." is followed
    CHECK(path_is_protected("/docs\\..\\sys"));
    CHECK(path_is_protected("/a/b/../../sys"));
    // ".." leaves the directory in path_resolve() but stays in it on exFAT, which has no ".."
    // entries: FatFs would open /var/conf/x and /sys/log/auth.log there (#299).
    CHECK(path_is_protected("/var/conf/..\\x"));
    CHECK(path_is_protected("/sys/..\\roots.pem"));
    // Names FatFs treats as different, so not protected.
    CHECK(!path_is_protected("/ sys/x"));         // leading spaces are kept
    CHECK(path_is_protected("/sys/../x"));        // /sys/x on exFAT (see above)
    CHECK(!path_is_protected("/x/../y"));           // /y resolved, /x/y on exFAT
    CHECK(!path_is_protected("/.. /sys"));        // ".. " is a (bad) name, not the parent...
    CHECK(path_is_protected("/../sys"));          // ...but ".." is, clamped at the root
    CHECK(!path_is_protected("/sy\xc5\xbf"));       // U+017F isn't case-folded to 's' by FatFs
}

TEST(conf_dir_is_protected) {
    CHECK(path_is_protected("/var/conf"));
    CHECK(path_is_protected("/var/conf/"));
    CHECK(path_is_protected("/var/conf/tls/roots.pem"));
    CHECK(path_is_protected("/var/conf/mail/work"));
    CHECK(path_is_protected("/var/conf/tmp/x"));
    CHECK(path_is_protected("/var"));               // renaming /var would take /var/conf along
    CHECK(path_is_protected("/var/"));
    CHECK(!path_is_protected("/var/tmp"));          // the rest of /var isn't
    CHECK(!path_is_protected("/var/tmp/x"));
    CHECK(!path_is_protected("/var/confs"));
    CHECK(!path_is_protected("/var/con"));
    CHECK(!path_is_protected("/docs/var/conf/x"));   // only at the top
    CHECK(!path_is_protected("/variant"));
    CHECK(!path_is_protected("/conf"));
}

TEST(conf_dir_fatfs_aliases) {
    CHECK(path_is_protected("/VAR/CONF/auth.log"));
    CHECK(path_is_protected("/Var/Conf"));
    CHECK(path_is_protected("/var./conf./x"));
    CHECK(path_is_protected("/var /conf /x"));
    CHECK(path_is_protected("\\var\\conf\\auth.log"));
    CHECK(path_is_protected("/var//conf"));
    CHECK(path_is_protected("/var/./conf/x"));
    CHECK(path_is_protected("/var/tmp/../conf/x"));
    CHECK(path_is_protected("/docs/../var/conf"));
    CHECK(path_is_protected("/var/conf/../conf/x"));
    CHECK(path_is_protected("/var/conf/../mail"));   // /var/conf/mail on exFAT
    CHECK(path_is_protected("/VAR."));
    CHECK(path_is_protected("/var/conf\x01"));      // fails closed like /sys
}

TEST(protected_dir_fails_closed) {
    CHECK(path_is_protected("0:/sys"));           // drive prefix
    CHECK(path_is_protected("/0:/docs"));           // any ':' at all
    char lng[600];
    memset(lng, 'a', sizeof(lng) - 1);
    lng[0] = '/';
    lng[sizeof(lng) - 1] = '\0';
    CHECK(path_is_protected(lng));                  // too long to check
    // FatFs ends a path at a control character: "/sys\x01" is "/sys" to it.
    CHECK(path_is_protected("/sys\x01"));
    CHECK(path_is_protected("/sys\x01zz/y"));
    CHECK(path_is_protected("/sys\tz"));
    CHECK(path_is_protected("sys\x1f"));
    CHECK(path_is_protected("/docs/a\nb"));         // anywhere in the path
    CHECK(path_is_protected("/docs\x7f"));
}

// The owner's data under /var stays writable from SSH (docs/design/fs-layout.md §3): mail, its
// sync state, Lua, the inbox, the staging directory. Only /var itself and /var/conf aren't.
TEST(var_data_is_writable) {
    CHECK(!path_is_protected("/var/mail"));
    CHECK(!path_is_protected("/var/mail/work/cur/1.2.sos"));
    CHECK(!path_is_protected("/var/mail/_state/work/INBOX.state"));
    CHECK(!path_is_protected("/var/lua/autorun.lua"));
    CHECK(!path_is_protected("/var/lua/lib/json.lua"));
    CHECK(!path_is_protected("/var/inbox/man.bundle"));
    CHECK(!path_is_protected("/var/tmp/x"));
    CHECK(path_is_protected("/var/conf/mail/work"));        // the accounts are settings
    CHECK(path_is_protected("/var/mail/../conf/mail/work"));
}

// The places stores used to live are the user's own now (fs-layout.md §6): not protected.
TEST(old_store_paths_are_not_protected) {
    CHECK(!path_is_protected("/certs/roots.pem"));
    CHECK(!path_is_protected("/var/log/auth.log"));
    CHECK(!path_is_protected("/mail/_accts/work"));
    CHECK(!path_is_protected("/man/ls.txt"));
    CHECK(!path_is_protected("/tz/zones.bundle"));
}

// The console-only places, said positively: what's in doubt is "no".
TEST(console_only_is_said_positively) {
    CHECK(path_is_console_only("/sys"));
    CHECK(path_is_console_only("/sys/x.sh"));
    CHECK(path_is_console_only("/SYS./x.sh"));                  // as FatFs matches names
    CHECK(path_is_console_only("/var/conf"));
    CHECK(path_is_console_only("/var/conf/jobs/x.sh"));
    CHECK(path_is_console_only("/Var/Conf./x.lua"));
    CHECK(path_is_console_only("/sys/../sys/x.sh"));
    CHECK(!path_is_console_only("/var"));
    CHECK(!path_is_console_only("/var/"));
    CHECK(!path_is_console_only("/var/lua/x.lua"));
    CHECK(!path_is_console_only("/tmp/x.sh"));
    CHECK(!path_is_console_only("/var/conf/../../tmp/x.sh"));
    CHECK(!path_is_console_only("/sys/../tmp/x.sh"));            // path_resolve() follows ".." up
    CHECK(!path_is_console_only("0:/tmp/x.sh"));
    CHECK(!path_is_console_only("/0:/tmp/x.sh"));
    CHECK(!path_is_console_only("/tmp/a:b.sh"));
    CHECK(!path_is_console_only("/sys/a:b.sh"));                // any ':' at all
    CHECK(!path_is_console_only("/sys\x01"));
    CHECK(!path_is_console_only("/sys/a\tb"));
    CHECK(!path_is_console_only("sys/x.sh"));                   // not absolute
    char lng[600];
    memset(lng, 'a', sizeof(lng) - 1);
    memcpy(lng, "/sys/", 5);
    lng[sizeof(lng) - 1] = '\0';
    CHECK(!path_is_console_only(lng));                          // too long to check
}

TEST(name_check) {
    static const char *const ok[] = {
        "pkg-1.2.tar.gz", "SHA256SUMS", "a", ".hidden", "my file.txt", "caf\xc3\xa9",
        "\xe6\x97\xa5\xe6\x9c\xac", "\xf0\x9f\x98\x80", "a+b=c,d;e[f]", "x..y",
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        const char *why = path_name_check(ok[i]);
        CHECK(why == NULL);
        if (why)
            fprintf(stderr, "  \"%s\": %s\n", ok[i], why);
    }
    static const char *const bad[] = {
        "", ".", "..", "a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b",
        "trailing.", "trailing ", "a\x01", "\x1b[2J", "a\x7f",
        "\xc2\x9b" "x",                     // C1 CSI, UTF-8-encoded
        "\xff", "\xc3", "\xc3(", "\xc0\xaf", "\xe0\x80\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(path_name_check(bad[i]) != NULL);

    // 255 UTF-16 units at most: 255 ASCII, or 127 emoji (2 units each) plus one.
    static char name[1024];
    memset(name, 'n', 255);
    name[255] = '\0';
    CHECK(path_name_check(name) == NULL);
    name[255] = 'n';
    name[256] = '\0';
    CHECK(path_name_check(name) != NULL);
    char *p = name;
    for (int i = 0; i < 127; i++)
        p += sprintf(p, "\xf0\x9f\x98\x80");
    strcpy(p, "n");
    CHECK(path_name_check(name) == NULL);
    strcpy(p, "nn");
    CHECK(path_name_check(name) != NULL);
}

TEST_MAIN(
    RUN(relative_and_absolute);
    RUN(dots_and_slashes);
    RUN(backslash_separates);
    RUN(too_long_is_refused);
    RUN(basename);
    RUN(join);
    RUN(protected_dir);
    RUN(conf_dir_is_protected);
    RUN(conf_dir_fatfs_aliases);
    RUN(var_data_is_writable);
    RUN(old_store_paths_are_not_protected);
    RUN(console_only_is_said_positively);
    RUN(protected_dir_fatfs_aliases);
    RUN(protected_dir_fails_closed);
    RUN(name_check);
)
