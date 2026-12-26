// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/fuzz/ext4_model.h, the fuzz targets' judge of how a path is read on an ext4 card, held
// against the card itself: the file layer over the ext4 backend on a RAM disk. The model is
// written apart from the backend, so nothing but this says the two read a path alike.
//
// Over a small tree with the protected directories in it, and beside them the names that were the
// same on exFAT and are others here (/SYS, "/sys.", "/var "), names that look like "." and ".." and
// aren't ("...", ".. ", ". "), and names with bytes past 0x7f, seeded random paths are made of
// those names, ".", "..", a name that isn't there, '/' and now and then '\' (a byte of a name, not
// a separator), doubled and trailing separators, and now and then a character the layer
// refuses (anywhere in a name) or no '/' at the start. For each:
//   - the model says nothing reaches the card exactly where the layer says FS_INVAL;
//   - where the card finds an entry, the model's path names the same entry (by its identity),
//     and the model calls it protected exactly when it is one of the protected entries, which
//     are found by their plain names and compared by identity, not by the model's text; and a
//     time set through the path lands on the entry the model names;
//   - where the card finds the directory and not the last name, a directory made through the
//     path is at the model's path, and the model calls it protected exactly when the card says
//     its parent is one of the directories whose entries are all protected.
// Then, with fixed paths: a mode, an owner and a time set through a path that names a directory
// itself land on that directory (why the model reads such a path as one the card acts on),
// and the calls the model's header says refuse such a path do, and change nothing.
// Where the card finds nothing on the way the model may still name a path (it doesn't know
// what is on the card): that errs on the judge's side, and isn't checked.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "core/wdog.h"
#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"
#include "fs/fs_ext4.h"
#include "fuzz/ext4_model.h"
#include "test.h"

#define IMAGE_BYTES (32u << 20)
#define T0 1798761600                   // 2027-01-01 00:00:00 UTC

static ramdisk_t rd;

void wdog_feed(void) {
}

static fs_time_t now(void) {
    return fs_time_s(T0);
}

// The tree: directories end in '/'. The protected entries come first (PROTECTED of them), and
// among them, marked '!' at the start, the directories whose every entry is protected (/var
// is protected itself, and what is in it isn't unless it is /var/conf).
static const char *const tree[] = {
    "!/sys/", "!/sys/log/", "/sys/log/syslog", "!/sys/.../", "/sys/.../x", "!/sys/.. /",
    "/sys/caf\xc3\xa9", "/var/", "!/var/conf/", "/var/conf/x", "!/var/conf/. /",
    "/var/mail/", "/var/mail/x", "/var/sys/", "/var/.../", "/home/", "/home/sys/", "/home/var/",
    "/home/var/conf/", "/home/x", "/home/.../", "/home/.. /", "/home/. /", "/home/\xc3\xa9/",
    "/home/\xc3\xa9/x", "/SYS/", "/SYS/log/", "/sys./", "/sys./x", "/var /", "/var /conf/",
    "/x", "/\xff/", "/\xff/sys/",
};
#define TREE (sizeof tree / sizeof *tree)
#define PROTECTED 11

static fs_id_t protected_ids[PROTECTED];
static bool protected_inside[PROTECTED];        // every entry in it is protected

static void card_start(void) {
    if (!ramdisk_open(&rd, IMAGE_BYTES))
        exit(1);
    fs_ext4_device_t dev = {
        .bd = &rd.bd,
        .params = &ext4_format_default,
        .bytes = IMAGE_BYTES,
        .read = ramdisk_shape_read,
        .read_ctx = &rd,
        .now = now,
    };
    fs_ext4_attach(&dev);
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_ext4_backend.format(NULL, 0, &why) != FS_OK ||
        fs_ext4_backend.mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "test_ext4_model: no ext4 RAM disk: %s (%d) %s\n",
                why.words ? why.words : "", why.code, refusal);
        exit(1);
    }
    fs_init(&fs_ext4_backend);
    for (size_t i = 0; i < TREE; i++) {
        char p[64];
        bool inside = tree[i][0] == '!';
        snprintf(p, sizeof p, "%s", tree[i] + inside);
        size_t len = strlen(p);
        fs_err_t err;
        if (p[len - 1] == '/') {
            p[len - 1] = 0;
            err = fs_mkdir(&FS_SYSTEM, p);
        } else {
            fs_file_t f;
            err = fs_open(&f, &FS_SYSTEM, p, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
            if (err == FS_OK)
                err = fs_close(&f);
        }
        if (err != FS_OK) {
            fprintf(stderr, "test_ext4_model: %s: %s\n", p, fs_strerror(err));
            exit(1);
        }
        if (i < PROTECTED) {
            fs_stat_t st;
            if (fs_stat(&FS_SYSTEM, p, &st) != FS_OK)
                exit(1);
            protected_ids[i] = st.id;
            protected_inside[i] = inside;
        }
    }
}

static bool same_id(fs_id_t a, fs_id_t b) {
    return a.ino == b.ino && a.gen == b.gen;
}

static bool is_protected_entry(fs_id_t id) {
    for (size_t i = 0; i < PROTECTED; i++)
        if (same_id(id, protected_ids[i]))
            return true;
    return false;
}

// Is `id` a directory whose every entry is protected?
static bool is_protected_inside(fs_id_t id) {
    for (size_t i = 0; i < PROTECTED; i++)
        if (protected_inside[i] && same_id(id, protected_ids[i]))
            return true;
    return false;
}

// Does the card find a protected entry at p?
static bool finds_protected(const char *p) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, p, &st) == FS_OK && is_protected_entry(st.id);
}

#define SEEDS 40000

static uint64_t rng;

static uint32_t below(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16) % n;
}

static const char *const names[] = {
    "sys", "var", "conf", "mail", "home", "log", "x", "syslog", "SYS", "sys.", "var ", "..",
    ".", "..", "missing", "", "...", ".. ", ". ", "caf\xc3\xa9", "\xc3\xa9", "\xff", "..",
    "q\"*<>?|",                                        // FAT refused these: bytes of a name here
};
#define NAMES (sizeof names / sizeof *names)

// A character FatFs refused or cut a path at, a byte of a name here: ':', DEL, or a control
// character.
static char odd_char(void) {
    uint32_t k = below(2 + 31);
    return k < 2 ? ":\x7f"[k] : (char)(k - 2 + 1);
}

static void random_path(char *out, size_t cap) {
    size_t len = 0;
    unsigned depth = 1 + below(8);
    if (below(40) != 0)
        out[len++] = below(8) ? '/' : '\\';
    for (unsigned i = 0; i < depth && len + 16 < cap; i++) {
        if (i)
            out[len++] = below(8) ? '/' : '\\';
        if (below(120) == 0)
            out[len++] = odd_char();                // before a name, or alone
        const char *name = names[below(NAMES)];
        size_t nlen = strlen(name), cut = nlen ? below((uint32_t)nlen + 1) : 0;
        memcpy(out + len, name, cut);
        len += cut;
        if (below(120) == 0)
            out[len++] = odd_char();                // inside it
        memcpy(out + len, name + cut, nlen - cut);
        len += nlen - cut;
        if (below(120) == 0)
            out[len++] = odd_char();                // after it
    }
    if (below(6) == 0)
        out[len++] = '/';
    out[len] = 0;
}

// p with every ".." name made "." (as a reader that stays would have it): what the card finds
// for it tells the paths that are protected only because ".." goes up.
static void without_up(const char *p, char *out) {
    size_t len = 0;
    for (const char *c = p; *c;) {
        size_t n = strcspn(c, "/");
        if (n == 2 && c[0] == '.' && c[1] == '.')
            out[len++] = '.';
        else {
            memcpy(out + len, c, n);
            len += n;
        }
        c += n;
        if (*c)
            out[len++] = *c++;
    }
    out[len] = 0;
}

// The model and the card agree on what a path names, to read and to change.
TEST(the_model_names_what_the_card_finds) {
    unsigned found = 0, found_protected = 0, refused = 0, itself = 0, by_up = 0, not_by_up = 0,
             high = 0, made = 0, made_protected = 0, made_backslash = 0;
    for (uint32_t seed = 1; seed <= SEEDS; seed++) {
        rng = 0x9E3779B97F4A7C15ull * seed + 1;
        char p[200], c[202], q[208];
        random_path(p, sizeof p);
        bool reaches = ext4_model_path(p, c, sizeof c);
        fs_stat_t st;
        fs_err_t err = fs_stat(&FS_SYSTEM, p, &st);
        if (!reaches) {
            refused++;
            if (err != FS_INVAL) {
                fprintf(stderr, "seed %u: \"%s\": the model says refused, the layer %s\n",
                        (unsigned)seed, p, fs_strerror(err));
                CHECK_EQ(err, FS_INVAL);
            }
            continue;
        }
        if (err == FS_INVAL) {          // the layer's refusal, which the model didn't see
            fprintf(stderr, "seed %u: \"%s\": the layer refuses it, the model reads \"%s\"\n",
                    (unsigned)seed, p, c);
            CHECK(err != FS_INVAL);
        }
        bool prot = ext4_model_protected(c);
        if (err == FS_NOENT) {
            // The directory is there and the last name isn't: the create case. A directory
            // made through p is at the model's path, and protected as its parent says.
            fs_stat_t at, up;
            if (fs_stat(&FS_SYSTEM, c, &at) != FS_NOENT) {
                fprintf(stderr, "seed %u: \"%s\" read as \"%s\", which is there\n",
                        (unsigned)seed, p, c);
                CHECK(!"the model's path is missing too");
                continue;
            }
            fs_err_t mk = fs_mkdir(&FS_SYSTEM, p);
            if (mk != FS_OK) {          // every name here is one the card makes
                fprintf(stderr, "seed %u: mkdir \"%s\": %s\n", (unsigned)seed, p,
                        fs_strerror(mk));
                CHECK_EQ(mk, FS_OK);
                continue;
            }
            snprintf(q, sizeof q, "%s/..", c);
            bool is = fs_stat(&FS_SYSTEM, c, &at) == FS_OK && at.kind == FS_KIND_DIR &&
                      fs_stat(&FS_SYSTEM, q, &up) == FS_OK && is_protected_inside(up.id);
            bool there = fs_stat(&FS_SYSTEM, c, &at) == FS_OK;
            if (!there || prot != is) {
                fprintf(stderr, "seed %u: mkdir \"%s\" read as \"%s\": %s, protected %d, its "
                        "parent says %d\n", (unsigned)seed, p, c, there ? "made there" :
                        "not made there", prot, is);
                CHECK(there);
                CHECK_EQ(prot, is);
            }
            made++;
            made_protected += is;
            made_backslash += strchr(p, '\\') != NULL;
            if (there)
                CHECK_EQ(fs_remove(&FS_SYSTEM, c), FS_OK);
            CHECK_EQ(fs_stat(&FS_SYSTEM, p, &at), FS_NOENT);    // and gone by p's reading too
            continue;
        }
        if (err != FS_OK)
            continue;
        found++;
        fs_stat_t at;
        fs_err_t err_c = fs_stat(&FS_SYSTEM, c, &at);
        bool same = err_c == FS_OK && same_id(st.id, at.id) && st.kind == at.kind;
        bool is = is_protected_entry(st.id);
        if (!same || prot != is) {
            fprintf(stderr, "seed %u: \"%s\" read as \"%s\": %s, protected %d, the entry's %d\n",
                    (unsigned)seed, p, c, same ? "the same entry" : "another entry", prot, is);
            CHECK(same);
            CHECK_EQ(prot, is);
        }
        // A changing call walks as the reading one: a time set through p is the time of the
        // entry the model names.
        int64_t t = T0 - 1000000 + (int64_t)seed;
        fs_err_t set = fs_set_times(&FS_SYSTEM, p, fs_time_s(t));
        if (set != FS_OK || fs_stat(&FS_SYSTEM, c, &at) != FS_OK || at.mtime.sec != t) {
            fprintf(stderr, "seed %u: a time set through \"%s\" (%s) isn't \"%s\"'s\n",
                    (unsigned)seed, p, fs_strerror(set), c);
            CHECK(!"the time landed on the model's entry");
        }
        found_protected += is;
        itself += st.name[0] == 0;      // a directory named by itself
        for (const char *b = p; *b; b++)
            if ((unsigned char)*b >= 0x80) {
                high++;
                break;
            }
        without_up(p, q);
        by_up += is && !finds_protected(q);
        not_by_up += !is && finds_protected(q);
    }
    // The paths reach every case: found, found protected, refused, a directory by itself, a
    // directory made; and the cases that tell one reading from another: protected only because
    // ".." goes up, unprotected only because it does, a directory made with a '\' in its path
    // (a byte of a name), a name with a byte past 0x7f.
    printf("  found %u (%u protected, %u by itself, %u with a high byte), refused %u, made %u "
           "(%u protected, %u with a '\\')\n  protected only by \"..\" going up %u, unprotected "
           "only by it %u\n", found, found_protected, itself, high, refused, made,
           made_protected, made_backslash, by_up, not_by_up);
    CHECK(found > 2000);
    CHECK(found_protected > 300);
    CHECK(refused > 500);
    CHECK(itself > 500);
    CHECK(high > 100);
    CHECK(made > 500);
    CHECK(made_protected > 50);
    CHECK(by_up >= 10);
    CHECK(not_by_up >= 20);
    CHECK(made_backslash >= 20);
}

// The same answer from ext4_model_path_protected(), which the targets call.
TEST(the_one_call_says_the_same) {
    CHECK(ext4_model_path_protected("/sys"));
    CHECK(ext4_model_path_protected("/sys/log/syslog"));
    CHECK(!ext4_model_path_protected("\\sys\\x"));               // not absolute: refused
    CHECK(!ext4_model_path_protected("/sys\\x"));                // a name in the root
    CHECK(ext4_model_path_protected("/sys/a\\..\\x"));           // a name in /sys
    CHECK(ext4_model_path_protected("/sys/q\"*<>?|"));
    CHECK(ext4_model_path_protected("/var"));
    CHECK(ext4_model_path_protected("/var/"));
    CHECK(ext4_model_path_protected("/var/conf/tls/roots.pem"));
    CHECK(ext4_model_path_protected("/home/../sys/x"));         // up: /sys/x
    CHECK(ext4_model_path_protected("/var/mail/.."));           // /var itself
    CHECK(ext4_model_path_protected("/var/mail/../conf"));
    CHECK(ext4_model_path_protected("/../../sys"));             // the root's ".." is the root
    CHECK(!ext4_model_path_protected("/var/mail/x"));
    CHECK(!ext4_model_path_protected("/var/log/../x"));         // /var/x
    CHECK(!ext4_model_path_protected("/sys/../home/x"));
    CHECK(!ext4_model_path_protected("/SYS/x"));                // other names on this card
    CHECK(!ext4_model_path_protected("/sys./x"));
    CHECK(!ext4_model_path_protected("/var /conf"));
    CHECK(!ext4_model_path_protected("/Var/Conf"));
    CHECK(!ext4_model_path_protected("/system"));
    CHECK(!ext4_model_path_protected("/var/config"));
    CHECK(!ext4_model_path_protected("sys"));                   // the layer's refusal
    CHECK(!ext4_model_path_protected("/sys:x"));
    CHECK(!ext4_model_path_protected("/sys\x01"));              // other names, not /sys
    CHECK(ext4_model_path_protected("/sys/a:b"));
    CHECK(ext4_model_path_protected("/var/conf/a\nb"));
    CHECK(ext4_model_path_protected("/sys/caf\xc3\xa9"));        // a byte past 0x7f is a name's
    CHECK(ext4_model_path_protected("/sys/\xff"));
    CHECK(ext4_model_path_protected("/sys/.../x"));             // three dots: a name
    CHECK(ext4_model_path_protected("/sys/.. /x"));             // and "dot dot space"
    CHECK(!ext4_model_path_protected("/home/.../sys"));
    CHECK(!ext4_model_path_protected("/home/. /../../var/mail"));
    CHECK(ext4_model_path_protected("/home/. /../../var"));
    char small[4];
    CHECK(!ext4_model_path("/sys", small, sizeof small));       // "/sys" and its end: 5 bytes
    char fits[5];
    CHECK(ext4_model_path("/sys", fits, sizeof fits) && !strcmp(fits, "/sys"));
}

// A path that names a directory itself is one the card acts on: a mode, an owner and a time set
// through it land on that directory.
TEST(a_directory_named_by_itself_is_changed) {
    fs_stat_t st;
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail/..", 0700), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var", &st), FS_OK);
    CHECK_EQ(st.mode, 0700);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/conf/.", 7, 8), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/conf", &st), FS_OK);
    CHECK_EQ(st.uid, 7);
    CHECK_EQ(st.gid, 8);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/sys/log/", fs_time_s(T0 - 100)), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/sys/log", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, T0 - 100);
    CHECK(ext4_model_path_protected("/var/mail/..") && ext4_model_path_protected("/var/conf/.") &&
          ext4_model_path_protected("/sys/log/"));
}

// The calls the model's header says refuse a directory named by itself do, and change nothing:
// the model reads such a path as one the card acts on, which errs on the judge's side.
TEST(a_directory_named_by_itself_isnt_opened_made_removed_or_moved) {
    static const char *const itself[] = {"/var/mail/..", "/var/conf/.", "/sys/log/", "/home/var/..",
                                         "/"};
    static const char *const plain[] = {"/var", "/var/conf", "/sys/log", "/home", "/"};
    for (size_t i = 0; i < sizeof itself / sizeof *itself; i++) {
        fs_stat_t before, after;
        fs_file_t f;
        CHECK_EQ(fs_stat(&FS_SYSTEM, plain[i], &before), FS_OK);
        CHECK(fs_open(&f, &FS_SYSTEM, itself[i], FS_O_WRITE | FS_O_CREATE) != FS_OK);
        CHECK(fs_open(&f, &FS_SYSTEM, itself[i], FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) != FS_OK);
        CHECK(fs_open(&f, &FS_SYSTEM, itself[i], FS_O_WRITE) != FS_OK);
        CHECK(fs_mkdir(&FS_SYSTEM, itself[i]) != FS_OK);
        CHECK(fs_remove(&FS_SYSTEM, itself[i]) != FS_OK);
        CHECK(fs_rename(&FS_SYSTEM, itself[i], "/moved", 0) != FS_OK);
        CHECK(fs_rename(&FS_SYSTEM, "/x", itself[i], 0) != FS_OK);
        CHECK(fs_rename(&FS_SYSTEM, "/x", itself[i], FS_RENAME_REPLACE) != FS_OK);
        CHECK_EQ(fs_stat(&FS_SYSTEM, plain[i], &after), FS_OK);
        CHECK(same_id(before.id, after.id) && fs_time_same(before.mtime, after.mtime) &&
              before.size == after.size);
        CHECK_EQ(fs_stat(&FS_SYSTEM, "/moved", &after), FS_NOENT);
        CHECK_EQ(fs_stat(&FS_SYSTEM, "/x", &after), FS_OK);
    }
}

TEST_MAIN(
    card_start();
    RUN(the_model_names_what_the_card_finds);
    RUN(the_one_call_says_the_same);
    RUN(a_directory_named_by_itself_is_changed);
    RUN(a_directory_named_by_itself_isnt_opened_made_removed_or_moved);
)
