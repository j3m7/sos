// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file credential (docs/design/users.md §7): the fixed table behind files_cred() and
// files_cred_of() (src/files/files.c), and that nobody gained or lost a right when it took a
// real uid (step 3). Over the real files.c, sftp_fs.c and the layer, on the card in memory.
//
// What it pins is the answer to "may this session change /sys, /var itself or /var/conf": root,
// on any channel (step 5, decision 6): the console's root, a root shell over SSH and an SFTP
// session logged in as root. An ordinary user's shell or SFTP, cron's runner, a Lua script and the
// firmware with no credential may not; and a credential with uid 0 and no flag has no more rights
// than a user's (privilege is the flag, never `uid == 0`).

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/error.h>              // WS_PERMISSIONS
#include "test.h"

#include <wolfssh/error.h>              // WS_PERMISSIONS (the stand-in of tests/stubs/sftp)

// --- what files.c needs besides the layer (as test_sftp_fs.c) ----------------------------------

uint64_t time_us_64(void) { return 5000000; }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

#include "shell_pipe_stub.h"

// --- the configuration's groups (files_user_groups(), modes.c's on the board) --------------------

#define FAKE_GROUPS_MAX FS_CRED_GROUPS_MAX     // every group there can be (CONFIG_MAX_GROUPS)

static struct {
    uint16_t gid;
    uint16_t members[4];
    unsigned nmembers;
} fake_group[FAKE_GROUPS_MAX];
static unsigned fake_groups;

unsigned files_user_groups(uint16_t uid, uint16_t *gids) {
    unsigned n = 0;
    for (unsigned i = 0; i < fake_groups; i++)
        for (unsigned m = 0; m < fake_group[i].nmembers; m++)
            if (fake_group[i].members[m] == uid)
                gids[n++] = fake_group[i].gid;      // like config_user_groups(): up to the groups
    return n;
}

static void fake_reset(void) {
    memset(fake_group, 0, sizeof(fake_group));
    fake_groups = 0;
}

static void fake_add(uint16_t gid, uint16_t member) {
    fake_group[fake_groups].gid = gid;
    fake_group[fake_groups].members[0] = member;
    fake_group[fake_groups++].nmembers = 1;
}

// --- the users of the tests ---------------------------------------------------------------------

#define ALICE 1000
#define BOB   1001
#define CAROL 1002

static const shell_io_t io_console = {.name = "console", .console = true};
static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static const shell_io_t io_cron = {.name = "cron", .console = false};

static shell_t shell_as(const shell_io_t *io, uint16_t uid) {
    shell_t sh;
    memset(&sh, 0, sizeof(sh));
    sh.io = io;
    sh.login_uid = uid;
    return sh;
}

static void setup(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_mem_put("/sys/x", "s", 1);
    fs_mem_put("/var/conf/x", "c", 1);
    fs_mem_put("/var/inbox/x", "i", 1);
    // /var/inbox is anybody's (the card's layout makes it so, §5); /sys and /var/conf are root's.
    fs_set_mode(&FS_SYSTEM, "/var/inbox", 0777);
    fs_set_mode(&FS_SYSTEM, "/var/inbox/x", 0666);
}

// --- the table ------------------------------------------------------------------------------------

TEST(root_and_nobody_are_the_layers_own_records) {
    CHECK(files_cred_of(SHELL_UID_ROOT) == &FS_ROOT);
    CHECK(FS_ROOT.uid == 0 && (FS_ROOT.flags & FS_CRED_ROOT));
    CHECK(FS_USER.uid == FS_UID_NOBODY && FS_USER.gid == FS_UID_NOBODY && FS_USER.flags == 0);
    CHECK_EQ(FS_UID_NOBODY, SHELL_UID_NOBODY);
    CHECK(files_cred(NULL) == &FS_USER);
    // Nobody's uid is nobody's, on any channel: the console's channel doesn't make it root.
    CHECK(files_cred_of(SHELL_UID_NOBODY) == &FS_USER);
    shell_t console_nobody = shell_as(&io_console, SHELL_UID_NOBODY);
    CHECK(files_cred(&console_nobody) == &FS_USER);
}

// Root is root's credential on every channel: the console's, a shell over SSH, SFTP (no shell).
TEST(root_over_ssh_has_roots_credential_too) {
    CHECK(files_cred_of(SHELL_UID_ROOT) == &FS_ROOT);
    shell_t ssh_root = shell_as(&io_ssh, SHELL_UID_ROOT);
    CHECK(files_cred(&ssh_root) == &FS_ROOT);
    shell_t console = shell_as(&io_console, SHELL_UID_ROOT);
    CHECK(files_cred(&console) == &FS_ROOT);
    // A shell that was never bound to a channel is no one's, uid 0 or not (shell_is_root() too).
    shell_t unbound;
    memset(&unbound, 0, sizeof(unbound));
    CHECK(files_cred(&unbound) == &FS_USER && !shell_is_root(&unbound));
}

TEST(a_user_has_a_record_of_their_own_with_no_flag) {
    const fs_cred_t *a = files_cred_of(ALICE), *b = files_cred_of(BOB);
    CHECK(a != b && a != &FS_ROOT && a != &FS_USER && b != &FS_ROOT);
    CHECK(a->uid == ALICE && a->gid == ALICE && a->flags == 0);
    CHECK(b->uid == BOB && b->gid == BOB && b->flags == 0);
    CHECK(files_cred_of(ALICE) == a);
    shell_t sh = shell_as(&io_ssh, ALICE);
    CHECK(files_cred(&sh) == a);
    // Not even on the console's channel: the rule is root's alone.
    shell_t on_console = shell_as(&io_console, ALICE);
    CHECK(files_cred(&on_console)->flags == 0);
}

// A job keeps the pointer: later users change no record that was handed out.
TEST(a_record_never_moves_or_changes_meaning) {
    const fs_cred_t *a = files_cred_of(ALICE);
    const fs_cred_t keep = *a;
    for (uint16_t uid = 2000; uid < 2008; uid++)
        CHECK(files_cred_of(uid) != a);
    CHECK(files_cred_of(ALICE) == a);
    CHECK(a->uid == keep.uid && a->gid == keep.gid && a->flags == keep.flags);
}

// A `lua -b` script keeps the record its start took (script_host.c: files_cred_own() of its starter,
// script_uid()): the shell ended and its slot used again by another user, the record is still
// hers, at the same place.
TEST(a_kept_record_outlives_its_shell) {
    shell_t sh = shell_as(&io_ssh, ALICE);
    const fs_cred_t *kept = files_cred_own(sh.login_uid);
    memset(&sh, 0, sizeof(sh));                     // the shell is gone
    sh = shell_as(&io_ssh, BOB);                    // and its slot is bob's
    CHECK(files_cred(&sh) != kept);
    CHECK(kept == files_cred_of(ALICE) && kept->uid == ALICE && kept->flags == 0);
}

// `user del` (permissions.md §8): the record a job or a script still holds becomes "nobody"'s in
// place, the pointer unchanged; the uid gets no record again, and no shell of hers is anyone but
// nobody. Another user's record, root's and nobody's are untouched.
TEST(a_removed_users_record_becomes_nobodys) {
    const fs_cred_t *carol = files_cred_own(CAROL), *bob = files_cred_of(BOB);
    CHECK(carol && carol->uid == CAROL);
    shell_t sh = shell_as(&io_ssh, CAROL);
    CHECK(files_cred(&sh) == carol);
    files_cred_removed(CAROL);
    CHECK_EQ(carol->uid, FS_UID_NOBODY);            // what held it is nobody now
    CHECK_EQ(carol->gid, FS_UID_NOBODY);
    CHECK_EQ(carol->flags, 0);
    CHECK(files_cred_own(CAROL) == NULL);           // no login, no script as her
    CHECK(files_cred_of(CAROL) == &FS_USER);
    CHECK(files_cred(&sh) == &FS_USER);             // a shell of hers not yet ended
    CHECK(files_cred_of(BOB) == bob && bob->uid == BOB);
    files_cred_removed(SHELL_UID_ROOT);             // nothing to do for root or nobody
    files_cred_removed(SHELL_UID_NOBODY);
    CHECK(FS_ROOT.flags == FS_CRED_ROOT && FS_USER.uid == FS_UID_NOBODY);
    CHECK(files_cred_own(SHELL_UID_ROOT) == &FS_ROOT);
}

// --- groups (docs/design/groups.md §3.1) -----------------------------------------------------------

#define GROUP_A 2000
#define GROUP_B 2001

// /var/inbox/g: root's, group GROUP_A, 0640 (the group reads it); the way to it is anybody's.
static void group_file(void) {
    fs_mem_put("/var/inbox/g", "grp", 3);
    fs_set_owner(&FS_SYSTEM, "/var/inbox/g", 0, GROUP_A);
    fs_set_mode(&FS_SYSTEM, "/var/inbox/g", 0640);
}

static fs_err_t read_as(const fs_cred_t *who, const char *path) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, FS_O_READ);
    if (err == FS_OK)
        fs_close(&f);
    return err;
}

// A record is made with the user's groups; root's, nobody's and the system's have none.
TEST(a_record_is_made_with_its_users_groups) {
    fake_reset();
    fake_add(GROUP_A, BOB);
    fake_add(GROUP_B, BOB);
    const fs_cred_t *bob = files_cred_own(BOB);             // made earlier: groups_changed()
    files_cred_groups_changed();
    CHECK(bob && bob == files_cred_of(BOB));
    CHECK_EQ(bob->ngroups, 2);
    CHECK_EQ(bob->groups[0], GROUP_A);
    CHECK_EQ(bob->groups[1], GROUP_B);
    CHECK_EQ(bob->gid, BOB);                                // the own gid stays its uid
    // A new uid's record has them from the start, with no refresh.
    fake_add(GROUP_B, 2010);
    const fs_cred_t *fresh = files_cred_own(2010);
    CHECK(fresh && fresh->ngroups == 1 && fresh->groups[0] == GROUP_B);
    files_cred_groups_changed();
    CHECK(files_cred_own(2010) == fresh && fresh->ngroups == 1);
    // No one else: root, nobody and the system carry none, whatever the configuration says.
    fake_add(GROUP_A, SHELL_UID_ROOT);
    fake_add(GROUP_A, SHELL_UID_NOBODY);
    files_cred_groups_changed();
    CHECK_EQ(files_cred_own(SHELL_UID_ROOT)->ngroups, 0);
    CHECK_EQ(files_cred_own(SHELL_UID_NOBODY)->ngroups, 0);
    CHECK_EQ(FS_ROOT.ngroups, 0);
    CHECK_EQ(FS_USER.ngroups, 0);
    CHECK_EQ(FS_SYSTEM.ngroups, 0);
    fake_reset();
    files_cred_groups_changed();
    CHECK_EQ(bob->ngroups, 0);
    CHECK_EQ(bob->groups[0], 0);                            // and the slots are zero again
    CHECK_EQ(fresh->ngroups, 0);
}

// A user in every group there can be fills the credential's room exactly, last slot included.
TEST(a_credential_holds_every_group_there_is) {
    fake_reset();
    for (unsigned i = 0; i < FAKE_GROUPS_MAX; i++)
        fake_add((uint16_t)(2100 + i), BOB);
    files_cred_groups_changed();
    const fs_cred_t *bob = files_cred_of(BOB);
    CHECK_EQ(bob->ngroups, FS_CRED_GROUPS_MAX);
    CHECK_EQ(bob->groups[FS_CRED_GROUPS_MAX - 1], 2100 + FS_CRED_GROUPS_MAX - 1);
    fake_reset();
    files_cred_groups_changed();
    CHECK_EQ(bob->ngroups, 0);
}

// The changes of §3.1 and the answer of §6: a shell's credential (a pointer), the same record an
// SFTP session and a script hold, sees a join, a leave and a deleted group at its next check; a
// user outside the group never does.
TEST(a_held_credential_sees_a_change_at_once) {
    setup();
    group_file();
    fake_reset();
    shell_t alice_sh = shell_as(&io_ssh, ALICE), bob_sh = shell_as(&io_ssh, BOB);
    const fs_cred_t *alice = files_cred(&alice_sh), *bob = files_cred(&bob_sh);
    CHECK_EQ(read_as(alice, "/var/inbox/g"), FS_ACCES);
    CHECK_EQ(read_as(bob, "/var/inbox/g"), FS_ACCES);
    // group join
    fake_add(GROUP_A, ALICE);
    files_cred_groups_changed();
    CHECK(files_cred(&alice_sh) == alice);                  // the same record, changed in place
    CHECK_EQ(read_as(alice, "/var/inbox/g"), FS_OK);
    CHECK_EQ(read_as(bob, "/var/inbox/g"), FS_ACCES);       // a non-member, still refused
    fs_file_t f;
    CHECK_EQ(fs_open(&f, alice, "/var/inbox/g", FS_O_WRITE), FS_ACCES);   // 0640: no write
    CHECK_EQ(read_as(&FS_USER, "/var/inbox/g"), FS_ACCES);
    CHECK_EQ(read_as(&FS_ROOT, "/var/inbox/g"), FS_OK);
    // The own gid still works: a file of alice's group, which is her uid.
    fs_mem_put("/var/inbox/mine", "m", 1);
    fs_set_owner(&FS_SYSTEM, "/var/inbox/mine", 0, ALICE);
    fs_set_mode(&FS_SYSTEM, "/var/inbox/mine", 0640);
    CHECK_EQ(read_as(alice, "/var/inbox/mine"), FS_OK);
    // group leave
    CHECK_EQ(fs_open(&f, alice, "/var/inbox/g", FS_O_READ), FS_OK);
    fake_group[0].nmembers = 0;
    files_cred_groups_changed();
    CHECK_EQ(read_as(alice, "/var/inbox/g"), FS_ACCES);     // the next check
    char buf[4];
    size_t n = 0;
    CHECK_EQ(fs_read(&f, buf, sizeof(buf), &n), FS_OK);     // an open file stays open
    CHECK_EQ(n, 3);
    fs_close(&f);
    CHECK_EQ(read_as(alice, "/var/inbox/mine"), FS_OK);     // her own gid is untouched
    // group join again, then group del: the group's access goes with it
    fake_group[0].nmembers = 1;
    files_cred_groups_changed();
    CHECK_EQ(read_as(alice, "/var/inbox/g"), FS_OK);
    fake_reset();
    files_cred_groups_changed();
    CHECK_EQ(read_as(alice, "/var/inbox/g"), FS_ACCES);
    CHECK_EQ(alice->ngroups, 0);
}

// An SFTP session holds the same record: its next open follows the change.
TEST(an_sftp_session_sees_a_change_at_its_next_open) {
    setup();
    group_file();
    fake_reset();
    fake_add(GROUP_A, ALICE);
    files_cred_groups_changed();
    sftp_fs_serving(ALICE, true);
    int fd = sftp_fs_open("/var/inbox/g", SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fake_reset();                                           // group leave
    files_cred_groups_changed();
    CHECK(sftp_fs_open("/var/inbox/g", SFTP_FS_READ) < 0);
    fake_add(GROUP_A, ALICE);                               // group join
    files_cred_groups_changed();
    fd = sftp_fs_open("/var/inbox/g", SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    sftp_fs_serving_end();
    fake_reset();
    files_cred_groups_changed();
}

// `user del` empties the removed user's groups with the rest of the record (files_cred_removed()),
// and a later refresh doesn't bring them back, whatever the configuration still says.
TEST(a_removed_user_loses_the_groups_for_good) {
    setup();
    group_file();
    fake_reset();
    fake_add(GROUP_A, 2004);
    const fs_cred_t *dan = files_cred_own(2004);
    files_cred_groups_changed();                            // `group join`
    CHECK(dan && dan->ngroups == 1);
    shell_t sh = shell_as(&io_ssh, 2004);
    CHECK_EQ(read_as(files_cred(&sh), "/var/inbox/g"), FS_OK);
    files_cred_removed(2004);
    CHECK_EQ(dan->ngroups, 0);
    CHECK_EQ(dan->groups[0], 0);
    CHECK_EQ(read_as(dan, "/var/inbox/g"), FS_ACCES);
    files_cred_groups_changed();                            // the stale configuration lists her
    CHECK_EQ(dan->ngroups, 0);
    CHECK_EQ(dan->uid, FS_UID_NOBODY);
    CHECK_EQ(read_as(files_cred(&sh), "/var/inbox/g"), FS_ACCES);
    CHECK(files_cred_own(2004) == NULL);
    fake_reset();
    files_cred_groups_changed();
}

// Users added and removed often enough to use up the table: the uids that have no room get the
// unprivileged credential, never another user's record and never root's; the records already
// given out stay as they were.
TEST(a_full_table_gives_the_unprivileged_credential) {
    const fs_cred_t *first[64];
    unsigned have = 0, none = 0;
    for (uint16_t uid = 3000; uid < 3000 + 64; uid++) {
        const fs_cred_t *c = files_cred_of(uid);
        CHECK(c != &FS_ROOT);
        CHECK_EQ(c->flags, 0);
        if (c == &FS_USER) {
            none++;
            continue;
        }
        CHECK_EQ(c->uid, uid);                      // its own record, never another's
        first[have++] = c;
    }
    CHECK(have > 0 && have < 64 && none > 0);      // it filled, and it didn't run over
    for (unsigned i = 0; i < have; i++) {           // and the ones given out are still theirs
        CHECK(files_cred_of((uint16_t)(3000 + i)) == first[i]);
        CHECK_EQ(first[i]->uid, 3000 + i);
    }
    // A uid with no room, asked again, still has none.
    CHECK(files_cred_of(3000 + 63) == &FS_USER);
    // Root's record is not in that table's way.
    CHECK(files_cred_of(0) == &FS_ROOT);
    // A login asks for a record of the user's own instead (files_cred_own()) and is refused
    // without one: the full table has none for a new uid, and still has the ones it gave.
    CHECK(files_cred_own(3000 + 63) == NULL);
    CHECK(files_cred_own(5000) == NULL);
    for (unsigned i = 0; i < have; i++)
        CHECK(files_cred_own((uint16_t)(3000 + i)) == first[i]);
    CHECK(files_cred_own(SHELL_UID_ROOT) == &FS_ROOT);       // root and nobody never need room
    CHECK(files_cred_own(SHELL_UID_NOBODY) == &FS_USER);
    CHECK(files_cred_of(5000) == &FS_USER);                  // the others' answer is unchanged
}

// --- who may change a root-owned path (the invariant of step 3; the test of step 7) -------------

typedef struct {
    const char *name;
    const fs_cred_t *who;
    const shell_t *sh;           // the subject's shell (NULL: none)
    bool may;
} subject_t;

static bool layer_may_write(const fs_cred_t *who, const char *path) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, FS_O_WRITE);
    if (err == FS_OK)
        fs_close(&f);
    return err == FS_OK;
}

TEST(only_root_may_change_a_root_owned_path) {
    setup();
    shell_t console = shell_as(&io_console, SHELL_UID_ROOT);
    shell_t ssh_root = shell_as(&io_ssh, SHELL_UID_ROOT);
    shell_t alice = shell_as(&io_ssh, ALICE);
    shell_t console_user = shell_as(&io_console, ALICE);
    shell_t runner = shell_as(&io_cron, SHELL_UID_NOBODY);      // cron's runner, and Lua's shell
    const subject_t subjects[] = {
        {"the console's root", files_cred(&console), &console, true},
        {"a root shell over SSH", files_cred(&ssh_root), &ssh_root, true},
        {"the console as an ordinary user", files_cred(&console_user), &console_user, false},
        {"an ordinary user's shell", files_cred(&alice), &alice, false},
        {"cron's runner", files_cred(&runner), &runner, false},
        {"no shell (Lua)", files_cred(NULL), NULL, false},
        // SFTP: no shell, the session's user's credential.
        {"SFTP as root", files_cred_of(SHELL_UID_ROOT), NULL, true},
        {"SFTP as a user", files_cred_of(ALICE), NULL, false},
        // The firmware's own, from fixed sources.
        {"the firmware", &FS_SYSTEM, NULL, true},
    };
    static const char *const protected_paths[] = {"/sys/x", "/var/conf/x"};
    for (size_t i = 0; i < sizeof(subjects) / sizeof(subjects[0]); i++) {
        const subject_t *s = &subjects[i];
        for (size_t k = 0; k < sizeof(protected_paths) / sizeof(protected_paths[0]); k++) {
            CHECK(layer_may_write(s->who, protected_paths[k]) == s->may);
        }
        // Everything else is anybody's, as before.
        CHECK(layer_may_write(s->who, "/var/inbox/x"));
        // Reading is nobody's to refuse.
        fs_file_t f;
        CHECK_EQ(fs_open(&f, s->who, "/sys/x", FS_O_READ), FS_OK);
        fs_close(&f);
        // The changes by name: /var itself (renaming it takes /var/conf along), a new name in
        // /sys, a remove in /var/conf.
        CHECK((fs_mkdir(s->who, "/sys/d") == FS_OK) == s->may);
        CHECK((fs_remove(s->who, "/var/conf/x") == FS_OK) == s->may);
        CHECK((fs_rename(s->who, "/var/inbox/x", "/sys/moved", 0) == FS_OK) == s->may);
        setup();
    }
}

// A credential with uid 0 and no flag has no rights beyond a user's, however it was made.
TEST(uid_0_alone_is_no_privilege) {
    setup();
    fs_cred_t zero = {.uid = 0, .gid = 0, .flags = 0, .owner = FS_OWNER_CORE0};
    CHECK(!layer_may_write(&zero, "/sys/x"));
    CHECK(!layer_may_write(&zero, "/var/conf/x"));
    fs_cred_t flagged = {.uid = ALICE, .gid = ALICE, .flags = FS_CRED_ROOT, .owner = FS_OWNER_CORE0};
    CHECK(layer_may_write(&flagged, "/sys/x"));             // the flag decides, whoever's uid
}

// The shell's own rule is the one place the credential asks.
TEST(the_rule_of_where_root_may_act_is_one_function) {
    CHECK(shell_user_is_root(SHELL_UID_ROOT));
    CHECK(!shell_user_is_root(ALICE) && !shell_user_is_root(SHELL_UID_NOBODY));
    shell_t console = shell_as(&io_console, SHELL_UID_ROOT);
    shell_t ssh_root = shell_as(&io_ssh, SHELL_UID_ROOT);
    shell_t alice = shell_as(&io_ssh, ALICE);
    shell_t alice_console = shell_as(&io_console, ALICE);
    shell_t runner = shell_as(&io_cron, SHELL_UID_NOBODY);
    CHECK(shell_is_root(&console) && shell_is_root(&ssh_root));
    CHECK(!shell_is_root(&alice) && !shell_is_root(&alice_console) && !shell_is_root(&runner));
    // What stays on the console is the channel's, not the user's.
    CHECK(shell_is_console(&console) && !shell_is_console(&ssh_root));
    CHECK(shell_rights(&console) == (SHELL_ROOT | SHELL_CONSOLE));
    CHECK(shell_rights(&ssh_root) == SHELL_ROOT);
    CHECK(shell_rights(&alice) == 0 && shell_rights(&runner) == 0);
    CHECK(shell_rights(&alice_console) == SHELL_CONSOLE);
    // The shell's and the credential's answers are the same, for every kind of shell.
    const shell_t *all[] = {&console, &ssh_root, &alice, &alice_console, &runner};
    for (size_t i = 0; i < 5; i++)
        CHECK(shell_is_root(all[i]) == ((files_cred(all[i])->flags & FS_CRED_ROOT) != 0));
}

// --- SFTP: the session being served -------------------------------------------------------------

static int put_str(int fd, const char *s, unsigned at) {
    const unsigned ofst[2] = {at, 0};
    return sftp_fs_pwrite(fd, (const unsigned char *)s, (int)strlen(s), ofst);
}

TEST(sftp_takes_the_served_sessions_credential) {
    sftp_fs_serving_end();
    CHECK(sftp_fs_cred() == &FS_USER);                      // none named: unprivileged
    sftp_fs_serving(ALICE, true);
    CHECK(sftp_fs_cred() == files_cred_of(ALICE));
    CHECK_EQ(sftp_fs_cred()->uid, ALICE);
    sftp_fs_serving(SHELL_UID_ROOT, true);
    CHECK(sftp_fs_cred() == &FS_ROOT);
    sftp_fs_serving(SHELL_UID_ROOT, false);                 // root's key removed: nothing
    CHECK(sftp_fs_cred() == NULL);
    sftp_fs_serving(BOB, false);                            // its login isn't valid
    CHECK(sftp_fs_cred() == NULL);
    sftp_fs_serving_end();
    CHECK(sftp_fs_cred() == &FS_USER);
}

// What a user's session over SFTP may and may not do, call by call.
TEST(sftp_as_a_user_cannot_change_a_protected_path) {
    static const uint16_t who[] = {ALICE, BOB, SHELL_UID_NOBODY};
    for (size_t i = 0; i < 3; i++) {
        setup();
        sftp_fs_serving(who[i], true);
        CHECK_EQ(sftp_fs_open("/sys/y", SFTP_FS_WRITE | SFTP_FS_CREAT), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_open("/var/conf/y", SFTP_FS_WRITE | SFTP_FS_TRUNC), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_open("/sys/x", SFTP_FS_WRITE), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_remove("/sys/x"), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_rename("/var/inbox/x", "/var/conf/moved"), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_rename("/sys/x", "/var/inbox/moved"), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_mkdir("/sys/d"), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_rmdir("/var/conf"), WS_PERMISSIONS);
        CHECK_EQ(sftp_fs_setstat_check("/sys/x"), 0);                // the layer says no to each change
        CHECK_EQ(sftp_fs_chmod("/sys/x", 0666), -1);
        CHECK_EQ(sftp_fs_settime("/var/conf/x", 1700000000), -1);
        CHECK_EQ(sftp_fs_truncate("/sys/x", 0), -1);
        // What anybody may do goes through, and reading the protected paths too.
        int fd = sftp_fs_open("/var/inbox/new", SFTP_FS_WRITE | SFTP_FS_CREAT);
        CHECK(fd >= 0);
        CHECK_EQ(put_str(fd, "hi", 0), 2);
        CHECK_EQ(sftp_fs_close(fd), 0);
        CHECK_EQ(sftp_fs_mkdir("/var/inbox/d"), 0);
        CHECK_EQ(sftp_fs_remove("/var/inbox/new"), 0);
        fd = sftp_fs_open("/sys/x", SFTP_FS_READ);
        CHECK(fd >= 0);
        CHECK_EQ(sftp_fs_close(fd), 0);
        fs_dir_t d;
        CHECK_EQ(sftp_fs_opendir(&d, "/var/conf", &d), 0);
        CHECK_EQ(sftp_fs_closedir(&d, &d), 0);
    }
    sftp_fs_serving_end();
}

// An SFTP get in the middle when the file's owner, or root, changes it: the next read fails, so that
// the client doesn't take what it has for the whole file, and the file can be opened again.
TEST(sftp_reader_loses_the_file_to_its_owner) {
    enum { SHORTER, LONGER, REMOVED, REPLACED, MOVED, WAYS };
    for (int i = 0; i < 2 * WAYS; i++) {
        setup();
        const fs_cred_t *alice = files_cred_of(ALICE), *who = i % 2 ? &FS_ROOT : alice;
        int way = i / 2;
        fs_file_t f;
        size_t put;
        static const char *const names[] = { "/var/inbox/a", "/var/inbox/new" };
        for (int n = 0; n < 2; n++) {
            CHECK_EQ(fs_open(&f, alice, names[n], FS_O_WRITE | FS_O_CREATE), FS_OK);
            CHECK_EQ(fs_write(&f, "one two", 7, &put), FS_OK);
            CHECK_EQ(fs_close(&f), FS_OK);
        }
        sftp_fs_serving(BOB, true);
        int fd = sftp_fs_open(names[0], SFTP_FS_READ);
        CHECK(fd >= 0);
        unsigned char buf[8];
        const unsigned start[2] = { 0, 0 }, on[2] = { 4, 0 };
        CHECK_EQ(sftp_fs_pread(fd, buf, 4, start), 4);
        if (way == SHORTER || way == LONGER) {
            CHECK_EQ(fs_open(&f, who, names[0], FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
            CHECK_EQ(fs_write(&f, "new text", way == SHORTER ? 3 : 8, &put), FS_OK);
            CHECK_EQ(fs_close(&f), FS_OK);
        } else if (way == REMOVED) {
            CHECK_EQ(fs_remove(who, names[0]), FS_OK);
        } else {
            CHECK_EQ(way == MOVED ? fs_rename(who, names[0], "/var/inbox/b", 0)
                                  : fs_rename(who, names[1], names[0], FS_RENAME_REPLACE), FS_OK);
        }
        if (way == MOVED) {                                     // the file is as it was: it reads on
            CHECK_EQ(sftp_fs_pread(fd, buf, 4, on), 3);
            CHECK_EQ(sftp_fs_pread(fd, buf, 4, start), 4);
        } else {
            CHECK(sftp_fs_pread(fd, buf, 4, on) < 0);           // no end of file: a failure
            CHECK(sftp_fs_pread(fd, buf, 4, start) < 0);
        }
        CHECK_EQ(sftp_fs_close(fd), 0);
        fd = sftp_fs_open(names[0], SFTP_FS_READ);
        CHECK_EQ(fd >= 0, way < REMOVED || way == REPLACED);
        if (fd >= 0)
            CHECK_EQ(sftp_fs_close(fd), 0);
        sftp_fs_serving_end();
    }
}

// Ordinary users' sessions have 8 handles between them, 4 of them listings; root's session lists
// and opens files past that, up to its own two of each, and a place given back is anyone's again.
TEST(sftp_keeps_handles_for_root) {
    setup();
    static fs_dir_t d[7];
    static const char s1, s2, s3;
    int fds[10];
    // Two users' listings, all there are for them.
    sftp_fs_serving(ALICE, true);
    CHECK_EQ(sftp_fs_opendir(&d[0], "/var/inbox", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&d[1], "/var/inbox", &s1), 0);
    sftp_fs_serving(BOB, true);
    CHECK_EQ(sftp_fs_opendir(&d[2], "/var/inbox", &s2), 0);
    CHECK_EQ(sftp_fs_opendir(&d[3], "/var/inbox", &s2), 0);
    sftp_fs_serving(SHELL_UID_NOBODY, true);
    CHECK(sftp_fs_dirs_full(&s3));
    CHECK_EQ(sftp_fs_opendir(&d[4], "/var/inbox", &s3), -1);
    // And files, until the 8 are taken.
    for (int i = 0; i < 4; i++) {
        sftp_fs_serving(i % 2 ? ALICE : BOB, true);
        CHECK((fds[i] = sftp_fs_open("/sys/x", SFTP_FS_READ)) >= 0);
    }
    static const uint16_t users[] = {ALICE, BOB, SHELL_UID_NOBODY};
    for (size_t i = 0; i < 3; i++) {
        sftp_fs_serving(users[i], true);
        CHECK_EQ(sftp_fs_open("/sys/x", SFTP_FS_READ), -1);
    }
    // Root still lists, and still reads and writes files.
    sftp_fs_serving(SHELL_UID_ROOT, true);
    CHECK(!sftp_fs_dirs_full(&s3));
    CHECK_EQ(sftp_fs_opendir(&d[4], "/var/conf", &s3), 0);
    CHECK((fds[4] = sftp_fs_open("/var/conf/y", SFTP_FS_WRITE | SFTP_FS_CREAT)) >= 0);
    CHECK_EQ(put_str(fds[4], "hi", 0), 2);
    CHECK_EQ(sftp_fs_open("/sys/x", SFTP_FS_READ), -1);             // ten in all
    CHECK_EQ(sftp_fs_close(fds[4]), 0);
    CHECK_EQ(sftp_fs_opendir(&d[5], "/var/conf", &s3), 0);
    CHECK(sftp_fs_dirs_full(&s3));
    CHECK_EQ(sftp_fs_closedir(&d[5], &s3), 0);
    CHECK_EQ(sftp_fs_closedir(&d[4], &s3), 0);
    // A login that is no longer valid has no place, root's neither.
    sftp_fs_serving(SHELL_UID_ROOT, false);
    CHECK_EQ(sftp_fs_open("/sys/x", SFTP_FS_READ), -1);
    // Alice closes one: a user has it.
    sftp_fs_serving(ALICE, true);
    CHECK_EQ(sftp_fs_close(fds[1]), 0);
    sftp_fs_serving(BOB, true);
    CHECK((fds[1] = sftp_fs_open("/sys/x", SFTP_FS_READ)) >= 0);
    CHECK_EQ(sftp_fs_open("/sys/x", SFTP_FS_READ), -1);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(sftp_fs_close(fds[i]), 0);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(sftp_fs_closedir(&d[i], i < 2 ? &s1 : &s2), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    // Root's count with the others': with two of its listings open, users have two of their four.
    sftp_fs_serving(SHELL_UID_ROOT, true);
    CHECK_EQ(sftp_fs_opendir(&d[0], "/var/conf", &s3), 0);
    CHECK_EQ(sftp_fs_opendir(&d[1], "/var/conf", &s3), 0);
    sftp_fs_serving(ALICE, true);
    CHECK_EQ(sftp_fs_opendir(&d[2], "/var/inbox", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&d[3], "/var/inbox", &s1), 0);
    sftp_fs_serving(BOB, true);
    CHECK_EQ(sftp_fs_opendir(&d[4], "/var/inbox", &s2), -1);
    CHECK((fds[0] = sftp_fs_open("/sys/x", SFTP_FS_READ)) >= 0);
    CHECK_EQ(sftp_fs_close(fds[0]), 0);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(sftp_fs_closedir(&d[i], i < 2 ? &s3 : &s1), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    sftp_fs_serving_end();
}

// An SFTP session logged in as root changes the protected paths (decision 6), call by call, and
// leaves the rest as it was; a session whose root key was removed meanwhile does nothing.
TEST(sftp_as_root_may_change_a_protected_path) {
    setup();
    sftp_fs_serving(SHELL_UID_ROOT, true);
    int fd = sftp_fs_open("/var/conf/y", SFTP_FS_WRITE | SFTP_FS_CREAT);
    CHECK(fd >= 0);
    CHECK_EQ(put_str(fd, "hi", 0), 2);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/sys/y", SFTP_FS_WRITE | SFTP_FS_CREAT);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_mkdir("/sys/d"), 0);
    CHECK_EQ(sftp_fs_rename("/var/inbox/x", "/var/conf/moved"), 0);
    CHECK_EQ(sftp_fs_rename("/var/conf/moved", "/var/conf/moved2"), 0);
    CHECK_EQ(sftp_fs_settime("/var/conf/x", 1700000000), 0);
    CHECK_EQ(sftp_fs_truncate("/sys/x", 0), 0);
    CHECK_EQ(sftp_fs_remove("/var/conf/y"), 0);
    CHECK_EQ(sftp_fs_rmdir("/sys/d"), 0);
    size_t n;
    char got[8];
    CHECK_EQ(fs_mem_get("/var/conf/moved2", got, sizeof(got), &n), FS_OK);
    sftp_fs_serving(SHELL_UID_ROOT, false);                 // the key was removed from root
    CHECK_EQ(sftp_fs_open("/var/conf/z", SFTP_FS_WRITE | SFTP_FS_CREAT), -1);
    CHECK_EQ(sftp_fs_remove("/var/conf/x"), -1);
    sftp_fs_serving_end();
    CHECK_EQ(sftp_fs_open("/var/conf/z", SFTP_FS_WRITE | SFTP_FS_CREAT), WS_PERMISSIONS);   // none named
}

// The record of changes (users.md §8.4): what root changes in a protected path over SFTP is
// reported to the hook, once the change is made; nothing else is (an ordinary user's files, what
// failed, a read, a path that is not protected).
static char changes[1024];
static void hook(const char *what, const char *path, const char *to) {
    size_t n = strlen(changes);
    snprintf(changes + n, sizeof(changes) - n, "[%s %s%s%s]", what, path, to ? " -> " : "",
             to ? to : "");
}

TEST(what_root_changes_over_sftp_in_a_protected_path_is_reported) {
    setup();
    changes[0] = '\0';
    sftp_fs_set_change_hook(hook);
    sftp_fs_serving(SHELL_UID_ROOT, true);
    int fd = sftp_fs_open("/var/conf/y", SFTP_FS_WRITE | SFTP_FS_CREAT);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/sys/x", SFTP_FS_READ);              // a read: nothing
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_mkdir("/sys/d"), 0);
    CHECK_EQ(sftp_fs_rename("/var/conf/y", "/var/conf/y2"), 0);
    CHECK_EQ(sftp_fs_rmdir("/sys/d"), 0);
    CHECK_EQ(sftp_fs_remove("/var/conf/y2"), 0);
    CHECK_EQ(sftp_fs_remove("/var/conf/missing"), -1);      // failed: nothing
    fd = sftp_fs_open("/var/inbox/n", SFTP_FS_WRITE | SFTP_FS_CREAT);   // not protected: nothing
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK(!strcmp(changes, "[opened to write /var/conf/y][made directory /sys/d]"
                           "[renamed into /var/conf/y2 -> /var/conf/y][removed directory /sys/d]"
                           "[removed /var/conf/y2]"));
    // A rename INTO a protected path from outside is a change of it, reported with the
    // destination first; one OUT of it names the source first; both outside, nothing.
    changes[0] = '\0';
    fd = sftp_fs_open("/var/inbox/n", SFTP_FS_WRITE | SFTP_FS_CREAT);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_rename("/var/inbox/n", "/var/conf/n"), 0);
    CHECK_EQ(sftp_fs_rename("/var/conf/n", "/var/inbox/n2"), 0);
    CHECK_EQ(sftp_fs_rename("/var/inbox/n2", "/var/inbox/n3"), 0);
    CHECK(!strcmp(changes, "[renamed into /var/conf/n -> /var/inbox/n][renamed /var/conf/n -> "
                           "/var/inbox/n2]"));
    CHECK_EQ(sftp_fs_remove("/var/inbox/n3"), 0);
    // A user may not change a protected path, so nothing is reported for the refusal.
    changes[0] = '\0';
    sftp_fs_serving(ALICE, true);
    CHECK_EQ(sftp_fs_open("/var/conf/z", SFTP_FS_WRITE | SFTP_FS_CREAT), WS_PERMISSIONS);
    CHECK_EQ(changes[0], 0);
    // And with no session named nothing is reported.
    sftp_fs_serving_end();
    sftp_fs_set_change_hook(NULL);
}

// A step for a session whose login isn't valid is served nothing: not a read, not a listing, not
// a handle opened earlier. Its handles still close, so nothing leaks.
TEST(sftp_serves_nothing_for_a_login_that_is_not_valid) {
    setup();
    sftp_fs_serving(ALICE, true);
    int fd = sftp_fs_open("/var/inbox/x", SFTP_FS_READ | SFTP_FS_WRITE);
    CHECK(fd >= 0);
    CHECK_EQ(put_str(fd, "ok", 0), 2);
    sftp_fs_serving_end();

    sftp_fs_serving(ALICE, false);                          // the key was removed meanwhile
    unsigned char buf[4];
    const unsigned at0[2] = {0, 0};
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at0), -1);
    CHECK_EQ(put_str(fd, "no", 0), -1);
    CHECK_EQ(sftp_fs_open("/var/inbox/x", SFTP_FS_READ), -1);
    CHECK_EQ(sftp_fs_open("/var/inbox/n", SFTP_FS_WRITE | SFTP_FS_CREAT), -1);
    CHECK_EQ(sftp_fs_remove("/var/inbox/x"), -1);
    CHECK_EQ(sftp_fs_rename("/var/inbox/x", "/var/inbox/y"), -1);
    CHECK(sftp_fs_mkdir("/var/inbox/d") != 0);
    CHECK(sftp_fs_rmdir("/var/inbox") != 0);
    CHECK_EQ(sftp_fs_setstat_check("/var/inbox/x"), -1);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), -1);
    CHECK_EQ(sftp_fs_settime("/var/inbox/x", 1700000000), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 0), -1);
    fs_dir_t d;
    CHECK_EQ(sftp_fs_opendir(&d, "/var/inbox", &d), -1);
    CHECK_EQ(sftp_fs_close(fd), 0);                         // closing is cleanup, not service
    sftp_fs_serving_end();
    CHECK(!files_busy());
    size_t n;
    char got[8];
    CHECK_EQ(fs_mem_get("/var/inbox/x", got, sizeof(got), &n), FS_OK);
    CHECK(n == 2 && !memcmp(got, "ok", 2));               // untouched by the refused calls
}

TEST_MAIN(
    RUN(root_and_nobody_are_the_layers_own_records);
    RUN(root_over_ssh_has_roots_credential_too);
    RUN(a_user_has_a_record_of_their_own_with_no_flag);
    RUN(a_record_never_moves_or_changes_meaning);
    RUN(a_kept_record_outlives_its_shell);
    RUN(a_removed_users_record_becomes_nobodys);
    RUN(a_record_is_made_with_its_users_groups);
    RUN(a_credential_holds_every_group_there_is);
    RUN(a_held_credential_sees_a_change_at_once);
    RUN(an_sftp_session_sees_a_change_at_its_next_open);
    RUN(a_removed_user_loses_the_groups_for_good);
    RUN(uid_0_alone_is_no_privilege);
    RUN(the_rule_of_where_root_may_act_is_one_function);
    RUN(only_root_may_change_a_root_owned_path);
    RUN(sftp_takes_the_served_sessions_credential);
    RUN(sftp_as_a_user_cannot_change_a_protected_path);
    RUN(sftp_reader_loses_the_file_to_its_owner);
    RUN(sftp_keeps_handles_for_root);
    RUN(sftp_as_root_may_change_a_protected_path);
    RUN(what_root_changes_over_sftp_in_a_protected_path_is_reported);
    RUN(sftp_serves_nothing_for_a_login_that_is_not_valid);
    RUN(a_full_table_gives_the_unprivileged_credential);    // last: it uses up the table
)
