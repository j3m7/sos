// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>`'s card reader (src/files/script_fs.c) through the file layer, over its card in
// memory (src/fs/fs_mem.c, which answers as the ext4 backend does) and, as its twin, over ext4. The
// reader is taken from the command: script_command() is stood in for, and keeps the script_fs_t
// the command passes it. What it reads, the code its failures are worded from, and the identity
// script.c compares between two reads (decision 23: the file's id as fs_file_id() gives it, the
// inode and generation, with the size and the time).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"

#include "cron/cron.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/script_fs.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "time/timeconv.h"
#include "test.h"

// --- what script_fs.c needs around it -------------------------------------------------------

static bool mount_ok = true;
bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return mount_ok;
}

static uint32_t card_gen = 7;
uint32_t sdcard_generation(void) {
    return card_gen;
}
files_card_t files_card(void) {
    return card_gen;
}

// files.c's rule, stood in for: the shell each read asked for, and who it is: root's record for
// root, alice's (1000) and bob's (1001) own, nobody's for the rest.
static const shell_t *cred_sh;
static unsigned cred_asks;
static const fs_cred_t ALICE = {.uid = 1000, .gid = 1000};
static const fs_cred_t BOB = {.uid = 1001, .gid = 1001};
const fs_cred_t *files_cred(const shell_t *s) {
    cred_sh = s;
    cred_asks++;
    return s->login_uid == SHELL_UID_ROOT ? &FS_ROOT : s->login_uid == 1000 ? &ALICE
           : s->login_uid == 1001 ? &BOB : &FS_USER;
}

static char said[512];
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said, sizeof(said), fmt, ap);
    va_end(ap);
}

// The command's reader: what run_sh() passes to script_command().
static const script_fs_t *reader;
void script_command(shell_t *sh, int argc, char **argv, const script_fs_t *fs) {
    (void)sh, (void)argc, (void)argv;
    reader = fs;
}

// --- helpers --------------------------------------------------------------------------------

static shell_t sh;

// A script on the card: marked to run (0755), nobody's own unless `uid` says (0: root's).
static void put_as(uint16_t uid, unsigned mode, const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, (uint16_t)mode), FS_OK);
}

static void put(const char *path, const char *text) {
    put_as(FS_UID_NOBODY, 0755, path, text);
}

// `path`'s modification time, set beside the reader.
// As script.c compares two: field by field.
static bool same(const script_id_t *a, const script_id_t *b) {
    return a->card == b->card && a->ino == b->ino && a->gen == b->gen && a->size == b->size &&
           a->mtime == b->mtime && a->mtime_nsec == b->mtime_nsec && a->owner == b->owner &&
           a->mode == b->mode;
}

static void date(const char *path, int64_t mtime) {
    CHECK_EQ(fs_set_times(&FS_SYSTEM, path, fs_time_s(mtime)), FS_OK);
}

// What the backend itself says of `path`: its id (fs_file_id()).
static fs_id_t backend_id(const char *path) {
    fs_file_t f;
    fs_id_t id = { 0 };
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    return id;
}

static void card(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);    // a mount: a new card to the layer
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    mount_ok = true;
    static char name[] = "sh", file[] = "x";
    char *argv[] = { name, file, NULL };
    reader = NULL;
    script_commands[0].runv(&sh, 2, argv);
    CHECK(reader != NULL);
}

static void card_end(void) {
}

static char buf[300];
static const char *why;

static int read_at(const char *path, uint32_t off, script_id_t *id) {
    why = NULL;
    memset(buf, 0, sizeof(buf));
    return reader->read_at(&sh, path, off, buf, sizeof(buf) - 1, id, &why);
}

// --- tests ----------------------------------------------------------------------------------

TEST(reads_from_an_offset) {
    card();
    put("/s.sh", "echo one\necho two\n");
    script_id_t id;
    CHECK_EQ(read_at("/s.sh", 0, &id), 18);
    CHECK(!strcmp(buf, "echo one\necho two\n"));
    CHECK_EQ(read_at("/s.sh", 9, &id), 9);
    CHECK(!strcmp(buf, "echo two\n"));
    CHECK_EQ(read_at("/s.sh", 18, &id), 0);         // the end
    CHECK_EQ(read_at("/s.sh", 500, &id), 0);        // past it: no error
    CHECK(why == NULL);
    card_end();
}

// 2026-12-13 10:20:30 UTC.
#define WHEN timeconv_from_tm(126, 11, 13, 10, 20, 30)

// The identity's parts as the backend has them: the card, the file's id (the inode and its
// generation), the size, and the time.
TEST(the_identity_is_the_card_the_inode_the_size_and_the_time) {
    card();
    put("/s.sh", "echo hi\n");
    date("/s.sh", WHEN);
    fs_id_t fid = backend_id("/s.sh");
    script_id_t id;
    memset(&id, 0xA5, sizeof(id));
    CHECK_EQ(read_at("/s.sh", 0, &id), 8);
    CHECK_EQ(id.card, card_gen);
    CHECK(fid.ino != 0);
    CHECK_EQ(id.ino, fid.ino);
    CHECK_EQ(id.gen, fid.gen);
    CHECK_EQ(id.size, 8u);
    CHECK_EQ(id.mtime, WHEN);
    put("/empty.sh", "");
    CHECK_EQ(read_at("/empty.sh", 0, &id), 0);
    CHECK(id.ino != 0 && id.ino != fid.ino);        // an inode from the start
    CHECK_EQ(id.size, 0u);
    card_end();
}

// script.c's rule: two reads that see the same identity (same_file()) read the same file. The same
// file unchanged is the same; saved again with another date, or another size, or as another
// file, it isn't; an edit at the same size, id and date is not seen, as before (the lines are
// checked again).
TEST(the_same_file_is_the_same_identity_and_a_change_is_not) {
    card();
    put("/s.sh", "echo aa\n");
    date("/s.sh", WHEN);
    script_id_t a, b;
    memset(&a, 0x11, sizeof(a));
    memset(&b, 0x22, sizeof(b));
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    CHECK_EQ(read_at("/s.sh", 4, &b), 4);
    CHECK(same(&a, &b));              // unchanged, whatever the offset

    // Rewritten in place, same size, same date: the same identity.
    fs_file_t f;
    size_t bw;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/s.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&f, "echo bb\n", 8, &bw), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!strcmp(buf, "echo bb\n"));
    CHECK(same(&a, &b));

    // A second later: another identity, and back again the same.
    date("/s.sh", WHEN + 1);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!same(&a, &b));
    CHECK_EQ(b.mtime, a.mtime + 1);
    // A thousandth of a second later: another one too.
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/s.sh", (fs_time_t){ .sec = WHEN, .nsec = 1000000 }), FS_OK);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK_EQ(b.mtime, a.mtime);
    CHECK_EQ(b.mtime_nsec, 1000000);
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(same(&a, &b));

    // Another size, the same date.
    put("/s.sh", "echo ccc\n");
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 9);
    CHECK(!same(&a, &b));
    CHECK_EQ(b.size, 9u);

    // Another file at the same size and date: its own id.
    put("/t.sh", "echo aa\n");
    date("/t.sh", WHEN);
    CHECK_EQ(read_at("/t.sh", 0, &b), 8);
    CHECK(b.ino != a.ino);
    CHECK(!same(&a, &b));

    // The same file on another card (a mount since): another identity.
    put("/s.sh", "echo aa\n");
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    card_gen++;
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!same(&a, &b));
    CHECK_EQ(b.card, a.card + 1);
    card_end();
}

// The failures, in fs_strerror()'s words.
TEST(failures_keep_their_results) {
    card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);
    script_id_t id;
    CHECK_EQ(read_at("/none.sh", 0, &id), -1);
    CHECK(!strcmp(why, "no such file"));
    CHECK_EQ(read_at("/nodir/s.sh", 0, &id), -1);
    CHECK(!strcmp(why, "no such directory"));
    CHECK_EQ(read_at("/dir", 0, &id), -1);
    CHECK(!strcmp(why, "is a directory"));
    CHECK_EQ(read_at("/", 0, &id), -1);             // the root: as FatFs's f_stat() said
    CHECK(!strcmp(why, "invalid name"));
    CHECK_EQ(read_at("/a:b.sh", 0, &id), -1);       // a ':' is a name's byte (#1426)
    CHECK(!strcmp(why, "no such file"));
    char longname[300] = "/";
    memset(longname + 1, 'x', 260);                 // over 255 (decision 16)
    CHECK_EQ(read_at(longname, 0, &id), -1);
    CHECK(!strcmp(why, "name too long"));

    // A file open to write elsewhere: the layer's table says FS_BUSY.
    put("/w.sh", "echo\n");
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), -1);
    CHECK(!strcmp(why, "in use by another command"));
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), 5);

    // A read the card fails: FS_IO.
    put("/s.sh", "echo hi\n");
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(read_at("/s.sh", 0, &id), -1);
    CHECK(!strcmp(why, "the card failed a read or write (sd shows the counts)"));
    card_end();
}

// Each read opens as the shell the script runs in (files_cred(sh)), and holds nothing after.
TEST(reads_as_the_scripts_shell) {
    card();
    put("/s.sh", "echo\n");
    script_id_t id;
    cred_sh = NULL;
    cred_asks = 0;
    CHECK_EQ(read_at("/s.sh", 0, &id), 5);
    CHECK(cred_sh == &sh);
    CHECK_EQ(cred_asks, 1u);
    fs_file_t w;                                    // nothing held: it can be written
    CHECK_EQ(fs_open(&w, &FS_USER, "/s.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    card_end();
}

TEST(resolve_against_the_working_directory) {
    card();
    char path[SCRIPT_PATH_MAX];
    strcpy(sh.cwd, "/dir");
    CHECK(reader->resolve(&sh, "s.sh", path, sizeof(path)));
    CHECK(!strcmp(path, "/dir/s.sh"));
    CHECK_EQ(fs_mem_put("/dir-s.sh", "x", 1), FS_OK);
    CHECK(!reader->resolve(&sh, "/dir-s.sh/", path, sizeof(path)));    // sh: Not a directory
    said[0] = '\0';
    char tiny[8];
    CHECK(!reader->resolve(&sh, "long-name.sh", tiny, sizeof(tiny)));
    CHECK(!strcmp(said, "sh: path too long\n"));
    mount_ok = false;
    CHECK(!reader->resolve(&sh, "s.sh", path, sizeof(path)));
    card_end();
}

// --- the path rule is gone (docs/design/permissions.md §7) --------------------------------------

static const shell_io_t console_io = {.console = true};
static const shell_io_t ssh_io = {.console = false};

// What resolve() does with `name`: the path it gives, or NULL after refusing (said holds why).
static const char *resolved(const char *name) {
    static char path[SCRIPT_PATH_MAX];
    said[0] = '\0';
    return reader->resolve(&sh, name, path, sizeof(path)) ? path : NULL;
}

// The path rule is gone (permissions.md §7): any path resolves, for root too. What decides is the
// file's owner and mode at the read, below.
TEST(any_path_resolves_for_every_shell) {
    const char *any[] = {"/x.sh", "x.sh", "/tmp/x.sh", "/var/inbox/x.sh", "/var/conf/x.sh",
                         "/sys/x.sh", "/var/confx/x.sh", "../x.sh", "/var/conf/../x.sh",
                         "/var/lua/x.sh", "/sys/../x.sh", "//x.sh", "/var/conf/x.sh/", "0:/x.sh"};
    for (int who = 0; who < 3; who++) {
        card();
        // A ".." is followed only through a directory that is there (asdir.h).
        const char *passed[] = {"/var", "/var/conf", "/sys"};
        for (unsigned i = 0; i < 3; i++) {
            fs_err_t err = fs_mkdir(&FS_SYSTEM, passed[i]);
            CHECK(err == FS_OK || err == FS_EXIST);
        }
        if (who == 0) {
            sh.io = &console_io;
            sh.login_uid = SHELL_UID_ROOT;
            strcpy(sh.login_user, "root");
        } else if (who == 1) {
            sh.io = &ssh_io;
            sh.login_uid = SHELL_UID_ROOT;                // root over SSH: root too (decision 6)
            strcpy(sh.login_user, "root");
        } else {
            sh.io = &ssh_io;
            sh.login_uid = 1000;
            strcpy(sh.login_user, "alice");
        }
        for (unsigned i = 0; i < sizeof(any) / sizeof(any[0]); i++) {
            if (!resolved(any[i])) {
                printf("refused: %s -> %s", any[i], said);
                CHECK(0);
            }
        }
        CHECK_EQ(said[0], '\0');
        CHECK(!strcmp(resolved("/var/conf/x.sh"), "/var/conf/x.sh"));
        CHECK(!strcmp(resolved("/tmp/x.sh"), "/tmp/x.sh"));
        strcpy(sh.cwd, "/tmp");
        CHECK(!strcmp(resolved("x.sh"), "/tmp/x.sh"));
        strcpy(sh.cwd, "/");
        mount_ok = false;                           // the mount is the card's word, as before
        CHECK(resolved("/tmp/x.sh") == NULL);
        card_end();
    }
}

// --- the execute flag (permissions.md §3, §4) ----------------------------------------------------

// Each row: the shell's user, the file's owner and mode, and the words of the read: NULL for read.
typedef struct {
    uint16_t uid;            // the shell: SHELL_UID_ROOT, 1000 (alice), 1001 (bob), nobody
    uint16_t owner;          // the file's: 1000 here
    unsigned mode;
    const char *says;        // why not: the layer's words, or NULL
} run_row_t;

#define NOEXEC "not marked to run: chmod +x"
#define DENIED "permission denied"

static const run_row_t run_rows[] = {
    // The owner: owner bits.
    {1000, 1000, 0700, NULL}, {1000, 1000, 0500, NULL}, {1000, 1000, 0600, NOEXEC},
    {1000, 1000, 0644, NOEXEC}, {1000, 1000, 0100, DENIED}, {1000, 1000, 0300, DENIED},
    {1000, 1000, 0000, DENIED}, {1000, 1000, 0077, DENIED}, {1000, 1000, 0755, NULL},
    // Others: the others' bits, whatever the owner's.
    {1001, 1000, 0755, NULL}, {1001, 1000, 0705, NULL}, {1001, 1000, 0750, DENIED},
    {1001, 1000, 0744, NOEXEC}, {1001, 1000, 0700, DENIED}, {1001, 1000, 0701, DENIED},
    {1001, 1000, 0777, NULL},
    // Nobody (cron's runner, Lua's shell): others too.
    {SHELL_UID_NOBODY, 1000, 0755, NULL}, {SHELL_UID_NOBODY, 1000, 0750, DENIED},
    {SHELL_UID_NOBODY, 1000, 0644, NOEXEC},
    // Root: reads anything, but runs only what has an x bit somewhere.
    {SHELL_UID_ROOT, 1000, 0644, NOEXEC}, {SHELL_UID_ROOT, 1000, 0000, NOEXEC},
    {SHELL_UID_ROOT, 1000, 0100, NULL}, {SHELL_UID_ROOT, 1000, 0010, NULL},
    {SHELL_UID_ROOT, 1000, 0001, NULL}, {SHELL_UID_ROOT, 1000, 0755, NULL},
    {SHELL_UID_ROOT, 1000, 0700, NULL},
};

// cron.c's, for its runner.
static bool scheduled;
bool cron_refuses(const shell_t *s, const char *path) {
    (void)s;
    return scheduled && files_untrusted_why(&FS_ROOT, 0, path, NULL, 0);
}

static void shell_of(uint16_t uid) {
    sh.io = uid == SHELL_UID_ROOT ? &console_io : &ssh_io;
    sh.login_uid = uid;
    strcpy(sh.login_user, uid == SHELL_UID_ROOT ? "root" : uid == 1000 ? "alice" : "bob");
}

// A root shell is told, once, before it runs a file that isn't root's or that group or others can
// write (permissions.md §7 doesn't refuse it): nothing for a root-owned file nobody else may
// write, nothing for another user's shell, nothing for a file that isn't there.
TEST(root_is_warned_about_a_file_that_is_not_roots_alone) {
    static const char want[] =
        "sh: warning: /s.sh isn't root's, or group or others can write it: read it before you trust it\n";
    static const struct { uint16_t owner; unsigned mode; bool warns; } rows[] = {
        {0, 0755, false}, {0, 0700, false}, {0, 0644, false}, {0, 0775, true}, {0, 0757, true},
        {0, 0777, true}, {0, 0664, true}, {1000, 0755, true}, {FS_UID_NOBODY, 0700, true},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        card();
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);     // as the layout leaves the top
        put_as(rows[i].owner, rows[i].mode, "/s.sh", "echo\n");
        shell_of(SHELL_UID_ROOT);
        CHECK(resolved("/s.sh") != NULL);
        if (rows[i].warns ? strcmp(said, want) : said[0] != '\0') {
            printf("row %zu (owner %u, mode %o): said \"%s\"\n", i, (unsigned)rows[i].owner,
                   rows[i].mode, said);
            CHECK(0);
        }
        char at[32];
        CHECK((files_untrusted_why(&FS_ROOT, 0, "/s.sh", at, sizeof at) != NULL) == rows[i].warns);
        CHECK(!strcmp(at, rows[i].warns ? "/s.sh" : ""));
        scheduled = true;                                // root's schedule refuses it, and says nothing here
        CHECK((resolved("/s.sh") == NULL) == rows[i].warns && !said[0]);
        scheduled = false;
        shell_of(1000);                                  // an ordinary user's shell: no word
        CHECK(resolved("/s.sh") != NULL);
        CHECK_EQ(said[0], '\0');
        card_end();
    }
    // Root's own file, nobody else may write it, in a directory a user owns: that user may
    // rename another file over it before it is read.
    card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    put_as(0, 0644, "/home/alice/s.sh", "echo\n");
    shell_of(SHELL_UID_ROOT);
    CHECK(resolved("/home/alice/s.sh") != NULL);
    CHECK(strstr(said, "is in a directory that isn't root's alone") != NULL);
    card_end();
    // A directory of root's in it: the user may give its name to another.
    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice/a"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice/a/b"), FS_OK);
    put_as(0, 0644, "/home/alice/a/b/s.sh", "echo\n");
    CHECK(files_untrusted_why(&FS_ROOT, 0, "/home/alice/a/b/s.sh", NULL, 0) == NULL);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK(files_untrusted_why(&FS_ROOT, 1000, "/home/alice/a/b/s.sh", NULL, 0) == NULL);     // for that user's own entry
    char at[32];
    const char *above = files_untrusted_why(&FS_ROOT, 0, "/home/alice/a/b/s.sh", at, sizeof at);
    CHECK(!strcmp(at, "/home/alice"));
    CHECK(above && !strcmp(above, "is below a directory that isn't root's alone"));
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home", 0777), FS_OK);
    CHECK(files_untrusted_why(&FS_ROOT, 0, "/home/alice/a/b/s.sh", NULL, 0) != NULL);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home", 01777), FS_OK);
    CHECK(files_untrusted_why(&FS_ROOT, 0, "/home/alice/a/b/s.sh", NULL, 0) == NULL);
    card_end();
    card();                                              // ... and none in a sticky one
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/inbox"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/inbox", 01777), FS_OK);
    put_as(0, 0644, "/inbox/s.sh", "echo\n");
    shell_of(SHELL_UID_ROOT);
    CHECK(resolved("/inbox/s.sh") != NULL);
    CHECK_EQ(said[0], '\0');
    card_end();
    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    shell_of(SHELL_UID_ROOT);
    CHECK(resolved("/missing.sh") != NULL);              // not there: the read says so, not this
    CHECK_EQ(said[0], '\0');
    card_end();
}

// `sh` looks at the file when the line starts and reads it a pass later: one that isn't there yet is asked for who could
// put it there meanwhile. A sticky directory lets everybody.
TEST(a_file_that_is_not_there_yet) {
    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/ann"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/ann", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/inbox"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/inbox/roots"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/inbox", 01777), FS_OK);
    char at[32];
    static const struct { const char *path, *at; } t[] = {
        {"/x.sh", ""}, {"/ann/x.sh", "/ann"}, {"/ann/none/x.sh", "/ann"}, {"/inbox/x.sh", "/inbox"},
        {"/inbox/none/x.sh", "/inbox"}, {"/inbox/roots/x.sh", ""}, {"/ann", ""}, {"/inbox/roots", "/inbox"},
    };
    shell_of(SHELL_UID_ROOT);
    scheduled = true;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        const char *no = files_untrusted_why(&FS_ROOT, 0, t[i].path, at, sizeof at);
        CHECK(!strcmp(at, t[i].at) && !no == !*t[i].at);
        CHECK((resolved(t[i].path) == NULL) == (no != NULL));
    }
    scheduled = false;
    CHECK(resolved("/ann/x.sh") != NULL && said[0] == '\0');     // by hand: the read says that it isn't there
    // What can't be looked at isn't vouched for: the file, then its directory.
    put_as(0, 0644, "/x.sh", "echo\n");
    for (unsigned nth = 1; nth < 3; nth++) {
        fs_mem_fail(FS_MEM_STAT, nth, FS_IO);
        CHECK(files_untrusted_why(&FS_ROOT, 0, "/x.sh", NULL, 0) != NULL);
        fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
    }
    CHECK(files_untrusted_why(&FS_ROOT, 0, "/x.sh", NULL, 0) == NULL);
    card_end();
}

// The directory a file is in, when its path is over 255 bytes, isn't looked at: the file is then
// not vouched for (#1427; it used to pass). No command names a file there yet; `tar x`, `unzip`
// and SFTP make such places. At 255 bytes the directory is looked at as any other.
TEST(a_file_in_a_directory_past_255_bytes_is_not_vouched_for) {
    static char dir[300], path[320];
    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    strcpy(dir, "/");
    memset(dir + 1, 'a', 200);
    dir[201] = '\0';
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    strcat(dir, "/");
    memset(dir + 202, 'b', 53);                          // 255 bytes: the longest looked at
    dir[255] = '\0';
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    snprintf(path, sizeof(path), "%s/s.sh", dir);
    put_as(0, 0644, path, "echo\n");
    CHECK(files_untrusted_why(&FS_ROOT, 0, path, NULL, 0) == NULL);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, dir, 1000, 1000), FS_OK);
    const char *said_why = files_untrusted_why(&FS_ROOT, 0, path, NULL, 0);
    CHECK(said_why && !strcmp(said_why, "is in a directory that isn't root's alone"));
    card_end();

    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    dir[201] = '\0';
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    strcat(dir, "/");
    memset(dir + 202, 'b', 54);                          // 256 bytes: root's alone, all the same
    dir[256] = '\0';
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    snprintf(path, sizeof(path), "%s/s.sh", dir);
    put_as(0, 0644, path, "echo\n");
    said_why = files_untrusted_why(&FS_ROOT, 0, path, NULL, 0);
    CHECK(said_why && !strcmp(said_why, "is in a directory whose path is too long to check"));
    card_end();
}

TEST(a_script_is_read_to_run_by_owner_and_mode) {
    card();
    for (size_t i = 0; i < sizeof(run_rows) / sizeof(run_rows[0]); i++) {
        const run_row_t *r = &run_rows[i];
        put_as(r->owner, r->mode, "/s.sh", "echo\n");
        shell_of(r->uid);
        script_id_t id;
        int n = read_at("/s.sh", 0, &id);
        if (r->says ? (n >= 0 || !why || strcmp(why, r->says)) : n != 5) {
            printf("row %zu: uid %u owner %u mode %o: read %d, said %s, wanted %s\n", i,
                   (unsigned)r->uid, (unsigned)r->owner, r->mode, n, why ? why : "(nothing)",
                   r->says ? r->says : "(a read)");
            CHECK(0);
        }
    }
    card_end();
}

// The directories on the way need search (x) for the shell too: a marked script in a closed
// directory isn't read.
TEST(the_way_to_a_script_needs_search_on_each_directory) {
    card();
    put_as(1000, 0755, "/d/s.sh", "echo\n");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/d", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", 0711), FS_OK);
    script_id_t id;
    shell_of(1001);
    CHECK_EQ(read_at("/d/s.sh", 0, &id), 5);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", 0744), FS_OK);          // no search for others
    CHECK(read_at("/d/s.sh", 0, &id) < 0);
    CHECK(why && !strcmp(why, DENIED));
    shell_of(SHELL_UID_ROOT);
    CHECK_EQ(read_at("/d/s.sh", 0, &id), 5);
    card_end();
}

// A script read in pieces is tested at each: unmarked between two lines, the next read is refused;
// given away or marked differently, its identity is another's (the shell stops there); swapped
// for another file, the same.
TEST(a_script_unmarked_given_away_or_swapped_between_two_reads) {
    card();
    put_as(1000, 0755, "/s.sh", "echo one\necho two\n");
    shell_of(1000);
    script_id_t first, again;
    CHECK_EQ(read_at("/s.sh", 0, &first), 18);
    CHECK_EQ(first.owner, 1000u | (1000u << 16));       // uid, and the gid above it
    CHECK_EQ(first.mode, 0755u);
    CHECK_EQ(read_at("/s.sh", 9, &again), 9);
    CHECK(same(&first, &again));               // the same file, the same identity
    // Another mode (still marked): the identity moves.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s.sh", 0700), FS_OK);
    CHECK_EQ(read_at("/s.sh", 9, &again), 9);
    CHECK(!same(&first, &again));
    CHECK_EQ(again.mode, 0700u);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s.sh", 0755), FS_OK);
    // Given away: the owner differs.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/s.sh", 1001, 1001), FS_OK);
    CHECK_EQ(read_at("/s.sh", 9, &again), 9);                    // alice runs it as others: 0755
    CHECK(!same(&first, &again));
    CHECK_EQ(again.owner, 1001u | (1001u << 16));
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/s.sh", 1000, 1000), FS_OK);
    // Unmarked: the next read is refused, with the layer's words.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s.sh", 0644), FS_OK);
    CHECK(read_at("/s.sh", 9, &again) < 0);
    CHECK(why && !strcmp(why, NOEXEC));
    // Swapped for another file: the inode differs.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s.sh", 0755), FS_OK);
    CHECK_EQ(read_at("/s.sh", 0, &first), 18);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/s.sh"), FS_OK);
    put_as(1000, 0755, "/s.sh", "echo one\necho tre\n");
    CHECK_EQ(read_at("/s.sh", 9, &again), 9);
    CHECK(!same(&first, &again));
    card_end();
}

TEST_MAIN(
    RUN(any_path_resolves_for_every_shell);
    RUN(root_is_warned_about_a_file_that_is_not_roots_alone);
    RUN(a_file_that_is_not_there_yet);
    RUN(a_file_in_a_directory_past_255_bytes_is_not_vouched_for);
    RUN(a_script_is_read_to_run_by_owner_and_mode);
    RUN(the_way_to_a_script_needs_search_on_each_directory);
    RUN(a_script_unmarked_given_away_or_swapped_between_two_reads);
    RUN(reads_from_an_offset);
    RUN(the_identity_is_the_card_the_inode_the_size_and_the_time);
    RUN(the_same_file_is_the_same_identity_and_a_change_is_not);
    RUN(failures_keep_their_results);
    RUN(reads_as_the_scripts_shell);
    RUN(resolve_against_the_working_directory);
)
