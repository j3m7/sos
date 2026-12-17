// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/fuzz/ext4_model.h, the fuzz targets' judge of how a path is read on an ext4 card, held
// against the card itself: the file layer over the ext4 backend on a RAM disk. The model is
// written apart from the backend, so nothing but this says the two read a path alike.
//
// Over a small tree with the protected directories in it, and beside them the names that are
// the same on exFAT and others here (/SYS, "/sys.", "/var "), seeded random paths are made of
// those names, ".", "..", a name that isn't there, both separators, doubled and trailing ones,
// and now and then a character the layer refuses or no separator at the start. For each:
//   - the model says nothing reaches the card exactly where the layer says FS_INVAL;
//   - where the card finds an entry, the model's path names the same entry (by its identity),
//     and the model calls it protected exactly when it is one of the protected entries, which
//     are found by their plain names and compared by identity, not by the model's text;
//   - a time, a mode or an owner set through a path that names a directory itself lands on that
//     directory: why the model reads such a path as one the card acts on.
// Where the card finds nothing the model may still name a path (it doesn't know what is on the
// card): that errs on the judge's side, and isn't checked.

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

static int64_t now(void) {
    return T0;
}

// The tree: directories end in '/'. The protected entries come first (PROTECTED of them).
static const char *const tree[] = {
    "/sys/", "/sys/log/", "/sys/log/syslog", "/var/", "/var/conf/", "/var/conf/x",
    "/var/mail/", "/var/mail/x", "/var/sys/", "/home/", "/home/sys/", "/home/var/",
    "/home/var/conf/", "/home/x", "/SYS/", "/SYS/log/", "/sys./", "/sys./x", "/var /",
    "/var /conf/", "/x",
};
#define TREE (sizeof tree / sizeof *tree)
#define PROTECTED 6

static fs_id_t protected_ids[PROTECTED];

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
        snprintf(p, sizeof p, "%s", tree[i]);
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

static uint64_t rng;

static uint32_t below(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16) % n;
}

static const char *const names[] = {
    "sys", "var", "conf", "mail", "home", "log", "x", "syslog", "SYS", "sys.", "var ", "..",
    ".", "..", "missing", "",
};
#define NAMES (sizeof names / sizeof *names)

static void random_path(char *out, size_t cap) {
    size_t len = 0;
    unsigned depth = 1 + below(6);
    if (below(40) != 0)
        out[len++] = below(8) ? '/' : '\\';
    for (unsigned i = 0; i < depth && len + 16 < cap; i++) {
        if (i)
            out[len++] = below(8) ? '/' : '\\';
        len += (size_t)snprintf(out + len, cap - len, "%s", names[below(NAMES)]);
        if (below(60) == 0)
            out[len++] = "\"*:<>?|\x7f\x01\x1f"[below(10)];
    }
    if (below(6) == 0)
        out[len++] = '/';
    out[len] = 0;
}

// The model and the card agree on what a path names.
TEST(the_model_names_what_the_card_finds) {
    unsigned found = 0, found_protected = 0, refused = 0, itself = 0;
    for (uint32_t seed = 1; seed <= 20000; seed++) {
        rng = 0x9E3779B97F4A7C15ull * seed + 1;
        char p[160], c[162];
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
        if (err != FS_OK)
            continue;
        found++;
        fs_stat_t at;
        fs_err_t err_c = fs_stat(&FS_SYSTEM, c, &at);
        bool same = err_c == FS_OK && same_id(st.id, at.id) && st.kind == at.kind;
        bool prot = ext4_model_protected(c), is = is_protected_entry(st.id);
        if (!same || prot != is) {
            fprintf(stderr, "seed %u: \"%s\" read as \"%s\": %s, protected %d, the entry's %d\n",
                    (unsigned)seed, p, c, same ? "the same entry" : "another entry", prot, is);
            CHECK(same);
            CHECK_EQ(prot, is);
        }
        found_protected += is;
        itself += st.name[0] == 0;      // a directory named by itself
    }
    // The paths reach every case: found, found protected, refused, a directory by itself.
    CHECK(found > 3000);
    CHECK(found_protected > 500);
    CHECK(refused > 500);
    CHECK(itself > 1000);
}

// The same answer from ext4_model_path_protected(), which the targets call.
TEST(the_one_call_says_the_same) {
    CHECK(ext4_model_path_protected("/sys"));
    CHECK(ext4_model_path_protected("/sys/log/syslog"));
    CHECK(ext4_model_path_protected("\\sys\\x"));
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
    CHECK(!ext4_model_path_protected("sys"));                   // the layer's refusals
    CHECK(!ext4_model_path_protected("/sys:x"));
    CHECK(!ext4_model_path_protected("/sys\x01"));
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
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/sys/log/", T0 - 100), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/sys/log", &st), FS_OK);
    CHECK_EQ(st.mtime, T0 - 100);
    CHECK(ext4_model_path_protected("/var/mail/..") && ext4_model_path_protected("/var/conf/.") &&
          ext4_model_path_protected("/sys/log/"));
}

TEST_MAIN(
    card_start();
    RUN(the_model_names_what_the_card_finds);
    RUN(the_one_call_says_the_same);
    RUN(a_directory_named_by_itself_is_changed);
)
