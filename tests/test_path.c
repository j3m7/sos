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

// '\' is a byte of a name, as the card (ext4) reads it: only '/' separates, and "..\x" is a name,
// not the parent.
TEST(backslash_is_a_name_byte) {
    CHECK_RESOLVE("/", "/var/log/..\\x", "/var/log/..\\x");
    CHECK_RESOLVE("/var/log", "..\\x", "/var/log/..\\x");
    CHECK_RESOLVE("/docs", "\\a\\b", "/docs/\\a\\b");  // relative: a leading '\' isn't the root
    CHECK_RESOLVE("/", "a\\\\b//\\c", "/a\\\\b/\\c");
    CHECK_RESOLVE("/a/b", "..\\..", "/a/b/..\\..");
    CHECK_RESOLVE("/", "\\", "/\\");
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
    CHECK(path_name_at("/a/b.txt", 8) == 3 && path_name_at("b", 1) == 0);
    CHECK(path_name_at("/a/b.txt", 4) == 3 && path_name_at("/a/b.txt", 3) == 3 && path_name_at("/a/b.txt", 2) == 2);   // cut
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

TEST(protected_dir_spellings) {
    // Spellings of the same directory.
    CHECK(path_is_protected("//sys//x"));
    CHECK(path_is_protected("/./sys/./x"));
    CHECK(path_is_protected("/docs/../sys/x"));   // ".." is followed
    CHECK(path_is_protected("/a/b/../../sys"));
    CHECK(path_is_protected("/../sys"));          // ".." clamped at the root
    // ".." is also taken as staying where it is (as FatFs read it on exFAT, #299): kept, refusing
    // more.
    CHECK(path_is_protected("/sys/../x"));
    CHECK(!path_is_protected("/x/../y"));
    // A name is its bytes: these are names in /sys, so protected...
    CHECK(path_is_protected("/var/conf/..\\x"));
    CHECK(path_is_protected("/sys/..\\roots.pem"));
    // ...and these are other names than "sys", so not.
    CHECK(!path_is_protected("/SYS/x"));
    CHECK(!path_is_protected("/Sys"));
    CHECK(!path_is_protected("/sys./x"));
    CHECK(!path_is_protected("/sys ./x"));
    CHECK(!path_is_protected("/sys. . ."));
    CHECK(!path_is_protected("\\sys\\x"));
    CHECK(!path_is_protected("/sys\\x"));
    CHECK(!path_is_protected("/docs\\..\\sys"));
    CHECK(!path_is_protected("/ sys/x"));
    CHECK(!path_is_protected("/.. /sys"));        // ".. " is a name, not the parent
    CHECK(!path_is_protected("/sy\xc5\xbf"));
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

TEST(conf_dir_spellings) {
    CHECK(!path_is_protected("/VAR/CONF/auth.log"));         // other names (bytes)
    CHECK(!path_is_protected("/Var/Conf"));
    CHECK(!path_is_protected("/var/Conf"));
    CHECK(!path_is_protected("/var/conf./x"));
    CHECK(!path_is_protected("/var/conf /x"));
    CHECK(!path_is_protected("/var\\conf\\auth.log"));
    CHECK(path_is_protected("/var//conf"));
    CHECK(path_is_protected("/var/./conf/x"));
    CHECK(path_is_protected("/var/tmp/../conf/x"));
    CHECK(path_is_protected("/docs/../var/conf"));
    CHECK(path_is_protected("/var/conf/../conf/x"));
    CHECK(path_is_protected("/var/conf/../mail"));   // /var/conf/mail as exFAT read it
    CHECK(!path_is_protected("/VAR."));
    CHECK(!path_is_protected("/var/conf\x01"));     // another name
    CHECK(!path_is_protected("/var/conf:/x"));
    CHECK(path_is_protected("/var/conf/a:b"));
    CHECK(path_is_protected("/var/conf/\x01/\xff"));
}

TEST(protected_dir_fails_closed) {
    char lng[600];
    memset(lng, 'a', sizeof(lng) - 1);
    lng[0] = '/';
    lng[sizeof(lng) - 1] = '\0';
    CHECK(path_is_protected(lng));                  // too long to check
}

// ':', control characters and invalid UTF-8 are bytes of a name (#1426): beside a protected name
// they make another one, in a protected directory they are protected, and none hides a "/sys".
TEST(protected_dir_with_any_byte) {
    static const char odd[] = {':', '\x01', '\n', '\r', '\t', '\x1b', '\x7f', '\xff', '\xc3', '\x80'};
    for (size_t i = 0; i < sizeof(odd); i++) {
        static const struct {
            const char *before, *after;     // the byte goes between
            bool prot;
        } cases[] = {
            {"/sys", "", false}, {"/", "sys", false}, {"/s", "ys", false}, {"/sys", "/x", false},
            {"/var", "", false}, {"/var/conf", "", false}, {"/var/", "conf/x", false},
            {"/docs/a", "b", false}, {"/docs/", "/sys", false}, {"/..", "/sys", false},
            {"/sys/", "", true}, {"/sys/a", "b/c", true}, {"/var/conf/", "", true},
            {"/docs", "/../sys/x", true}, {"/", "/../var/conf/x", true}, {"//", "/..//sys", true},
        };
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            char p[64];
            snprintf(p, sizeof(p), "%s%c%s", cases[k].before, odd[i], cases[k].after);
            bool got = path_is_protected(p);
            CHECK(got == cases[k].prot);
            if (got != cases[k].prot)
                fprintf(stderr, "  \"%s\", byte %02x, \"%s\"\n", cases[k].before,
                        (unsigned char)odd[i], cases[k].after);
        }
    }
    CHECK(!path_is_protected("0:/sys"));        // no drives: a directory "0:"
    CHECK(path_is_in_log_dir("/sys/log/a:b"));
    CHECK(!path_is_in_log_dir("/sys/log:/a"));
    CHECK(!path_is_in_log_dir("/sys\x01/log/a"));
}

// The owner's data under /var stays writable from SSH (docs/design/fs-layout.md §3): mail, its
// sync state, Lua, the inbox, the staging directory. Only /var itself and /var/conf aren't.
TEST(var_data_is_writable) {
    CHECK(!path_is_protected("/var/mail"));
    CHECK(!path_is_protected("/var/mail/work/cur/1.2.sos"));
    CHECK(!path_is_protected("/var/mail/_state/work/INBOX.state"));
    CHECK(!path_is_protected("/var/lua/autorun.lua"));
    CHECK(!path_is_protected("/var/lua/lib/json.lua"));
    CHECK(!path_is_protected("/var/inbox/man.tgz"));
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

TEST(name_check) {
    static const char *const ok[] = {
        "pkg-1.2.tar.gz", "SHA256SUMS", "a", ".hidden", "my file.txt", "caf\xc3\xa9",
        "\xe6\x97\xa5\xe6\x9c\xac", "\xf0\x9f\x98\x80", "a+b=c,d;e[f]", "x..y",
        // A name is its bytes: no longer refused as FAT refused them.
        "a\\b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b", "trailing.", "trailing ", "...",
        "Foo::Bar.3pm", "C:", "\xff", "\xc3", "\xc3(", "\xc0\xaf", "\xed\xa0\x80",
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        const char *why = path_name_check(ok[i]);
        CHECK(why == NULL);
        if (why)
            fprintf(stderr, "  \"%s\": %s\n", ok[i], why);
        CHECK(path_remote_name_check(ok[i]) == NULL);
    }
    static const char *const bad[] = {
        "", ".", "..", "a/b", "/", "../x",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(path_name_check(bad[i]) != NULL);
        CHECK(path_remote_name_check(bad[i]) != NULL);
    }
    // A user's or an archive's name may hold control characters; one a server suggests may not.
    static const char *const control[] = {
        "a\x01", "\x1b[2J", "a\x7f", "a\nb", "\t", "\r",
        "\xc2\x80", "\xc2\x9b" "x", "a\xc2\x9f",      // C1, UTF-8-encoded (9b: CSI)
        "a\x9b" "b", "\x80", "\xc3\xa9\x9b", "\xe9x\x9b", "\xff\x9b",      // C1 as a byte in no sequence
    };
    for (size_t i = 0; i < sizeof(control) / sizeof(control[0]); i++) {
        CHECK(path_name_check(control[i]) == NULL);
        CHECK(path_remote_name_check(control[i]) != NULL);
    }
    CHECK(path_remote_name_check("\xc2\xa0" "x") == NULL);     // past C1
    CHECK(path_remote_name_check("\xe2\x80\x93 \xc3\x9f") == NULL);   // 80, 93, 9f in sequences
    CHECK(path_remote_name_check("caf\xe9") == NULL);          // Latin-1: no control
    CHECK(path_remote_name_check("\xc2") == NULL);             // cut: invalid, no control

    // 255 bytes at most (ext4's limit): 255 ASCII, or 63 emoji (4 bytes each) plus 3 bytes.
    static char name[1024];
    memset(name, 'n', 255);
    name[255] = '\0';
    CHECK(path_name_check(name) == NULL);
    name[255] = 'n';
    name[256] = '\0';
    CHECK(path_name_check(name) != NULL);
    char *p = name;
    for (int i = 0; i < 63; i++)
        p += sprintf(p, "\xf0\x9f\x98\x80");
    strcpy(p, "nnn");
    CHECK(path_name_check(name) == NULL);
    strcpy(p, "nnnn");
    CHECK(path_name_check(name) != NULL);
    // 127 emoji were 254 UTF-16 units, under FatFs's limit; as 508 bytes, over ext4's.
    p = name;
    for (int i = 0; i < 127; i++)
        p += sprintf(p, "\xf0\x9f\x98\x80");
    CHECK(path_name_check(name) != NULL);
    CHECK(!strcmp(path_name_check(name), "too long"));
}

TEST(how_a_path_ends) {
    static const char *const dirs[] = {"a/", "/", ".", "..", "a/.", "a/..", "a/./", "../"};
    static const char *const names[] = {"a", "a/b", ".a", "..a", "a.", "a..", "...", ".../a", ""};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        CHECK(path_names_dir(dirs[i]));
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        CHECK(!path_names_dir(names[i]) && !path_ends_in_dots(names[i]));
    CHECK(path_ends_in_dots(".") && path_ends_in_dots("..//") && path_ends_in_dots("a/b/.."));
    CHECK(!path_ends_in_dots("a/") && !path_ends_in_dots("/") && !path_ends_in_dots("../a"));
}

TEST_MAIN(
    RUN(how_a_path_ends);
    RUN(relative_and_absolute);
    RUN(dots_and_slashes);
    RUN(backslash_is_a_name_byte);
    RUN(too_long_is_refused);
    RUN(basename);
    RUN(join);
    RUN(protected_dir);
    RUN(conf_dir_is_protected);
    RUN(conf_dir_spellings);
    RUN(var_data_is_writable);
    RUN(old_store_paths_are_not_protected);
    
    RUN(protected_dir_spellings);
    RUN(protected_dir_fails_closed);
    RUN(protected_dir_with_any_byte);
    RUN(name_check);
)
