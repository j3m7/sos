// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `key`, `user` and `ssh` commands (moved from shell/shell.c, docs/design/build-features.md
// §4.1; users and the keys listed for them: docs/design/users.md §4, §9).
//
// The login name selects the user and the key must be listed for it (ssh_login.c, users.md §5):
// what `key add`, `key del` and `user del` change here decides who logs in, and a session whose
// key is no longer listed for its user ends at sshd's next pass.

#include "ssh/ssh_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/config.h"
#include "core/log.h"
#include "core/settings.h"
#include "shell/termtext.h"
#include "ssh/sshd.h"
#if SOS_HAVE_FILES
#include "cron/cron.h"
#include "files/files.h"
#include "files/sdcard.h"
#endif
#include "native/native.h"
#if SOS_HAVE_LUA
#include "script/script_host.h"
#endif

// --- users ---------------------------------------------------------------------------------------

// The names of a key's users, as `key add` takes them: root and the others, comma-separated, in
// the order the key lists them, and "+sudo" last if it may use `sudo`. Cut at buflen (a key holds at
// most 8: 8 x 17 bytes fit).
#define SUDO_MARK "+sudo"
static void users_text(const sos_config_t *c, const config_key_t *k, char *buf, size_t buflen) {
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned i = 0; i < k->uid_count && n + 1 < buflen; i++) {
        if (k->uids[i] == CONFIG_UID_SUDO)
            continue;
        const char *name = config_user_name(c, k->uids[i]);
        n += (size_t)snprintf(buf + n, buflen - n, "%s%s", n ? "," : "", name ? name : "?");
        if (n >= buflen)
            n = buflen - 1;
    }
    if (config_key_has_user(k, CONFIG_UID_SUDO))
        snprintf(buf + n, buflen - n, "%s" SUDO_MARK, n ? "," : "");
}

// Room for the names of every user a key can list.
#define USERS_TEXT_MAX (CONFIG_KEY_USERS_MAX * (CONFIG_USER_NAME_MAX + 1) + 1)

// The uid a word in a key's list of users stands for: a user's, or the "may sudo" entry. -1: none.
static int key_uid(const sos_config_t *c, const char *word) {
    return strcmp(word, SUDO_MARK) ? config_user_find(c, word) : CONFIG_UID_SUDO;
}

// The uids of a comma-separated list of names ("root,alice,+sudo") into uids[CONFIG_KEY_USERS_MAX], each
// once: *n of them. NULL, or why not (an unknown name, an empty one).
static const char *parse_users(const sos_config_t *c, const char *list, uint16_t *uids,
                               unsigned *n, char *why, size_t whylen) {
    *n = 0;
    if (!*list)
        return "no users given";
    while (*list) {
        size_t len = strcspn(list, ",");
        char name[CONFIG_USER_NAME_MAX + 1];
        if (!len) {
            return "an empty name in the list of users";
        }
        int uid = -1;
        if (len <= CONFIG_USER_NAME_MAX) {
            memcpy(name, list, len);
            name[len] = '\0';
            uid = key_uid(c, name);
        }
        if (uid < 0) {
            snprintf(why, whylen, "no user %.*s (make one with 'user add')",
                     (int)(len > CONFIG_USER_NAME_MAX ? CONFIG_USER_NAME_MAX : len), list);
            return why;
        }
        bool seen = false;
        for (unsigned i = 0; i < *n; i++)
            seen = seen || uids[i] == uid;
        if (!seen && *n >= CONFIG_KEY_USERS_MAX)    // root, all 7 users and +sudo
            return CONFIG_KEY_USERS_FULL;
        if (!seen)
            uids[(*n)++] = (uint16_t)uid;
        list += len;
        if (*list == ',') {
            list++;
            if (!*list)
                return "an empty name in the list of users";
        }
    }
    return NULL;
}

// The names of a user's groups, comma-separated ("" for none): up to 8 of 13 bytes fit.
#define GROUPS_TEXT_MAX (CONFIG_MAX_GROUPS * (CONFIG_GROUP_NAME_MAX + 1) + 1)

static void groups_text(const sos_config_t *c, uint16_t uid, char *buf, size_t buflen) {
    uint16_t gids[CONFIG_MAX_GROUPS];
    unsigned count = config_user_groups(c, uid, gids);
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned i = 0; i < count && n + 1 < buflen; i++) {
        const char *name = config_group_name(c, gids[i]);
        n += (size_t)snprintf(buf + n, buflen - n, "%s%s", i ? "," : "", name ? name : "?");
        if (n >= buflen)
            n = buflen - 1;
    }
}

// A user's line: their keys (a key lists at most 8 users, so one digit) and their groups.
static void user_row(shell_t *sh, const sos_config_t *c, const char *name, uint16_t uid) {
    char groups[GROUPS_TEXT_MAX];
    groups_text(c, uid, groups, sizeof(groups));
    if (groups[0])
        shell_printf(sh, "%-16s %5u  %-4u  %s\n", name, (unsigned)uid, config_user_key_count(c, uid),
                     groups);
    else
        shell_printf(sh, "%-16s %5u  %u\n", name, (unsigned)uid, config_user_key_count(c, uid));
}

static void user_list(shell_t *sh) {
    const sos_config_t *c = settings();
    shell_printf(sh, "%-16s %5s  %-4s  %s\n", "user", "uid", "keys", "groups");
    user_row(sh, c, "root", CONFIG_UID_ROOT);
    for (unsigned i = 0; i < c->user_count; i++)
        user_row(sh, c, c->users[i].name, c->users[i].uid);
}

unsigned user_reset_all(void) {
    unsigned stopped = 0;
    const sos_config_t *c = settings();
    for (unsigned i = 0; i < c->user_count; i++) {
        uint16_t uid = c->users[i].uid;
#if SOS_HAVE_LUA
        if (script_host_stop_user(uid))
            stopped++;
#endif
#if SOS_HAVE_NATIVE
        if (native_stop_user(uid))
            stopped++;
#endif
#if SOS_HAVE_FILES
        files_cred_removed(uid);
#endif
        (void)uid;
    }
#if SOS_HAVE_FILES
    bool task;
    cron_user_removed(CRON_ALL_USERS, &task);       // every user's entries go with the users
    if (task)
        stopped++;
#endif
    return stopped;
}

typedef struct { const char *name; uint16_t uid; unsigned keys; } user_change_t;

static const char *user_add_change(sos_config_t *cfg, void *arg) {
    user_change_t *u = arg;
    return config_user_add(cfg, u->name, &u->uid);
}

static const char *user_del_change(sos_config_t *cfg, void *arg) {
    user_change_t *u = arg;
    return config_user_remove(cfg, u->name, &u->keys);
}

static void user_add(shell_t *sh, const char *name) {
#if SOS_HAVE_FILES
    // A uid that has had a user before (after `config reset` the uids start over) has no
    // credential record any more (user_reset_all(), `user del`): its new user couldn't log in, and
    // must never get what ran under the old one's.
    unsigned next = config_next_uid(settings());
    if (next && !files_cred_own((uint16_t)next)) {
        shell_eprintf(sh, "not added: uid %u has no credential record (it was used before, or the "
                          "board's table is full): restart the board first\n", next);
        shell_job_failed(sh);
        return;
    }
#endif
    user_change_t u = {.name = name};
    const char *err = settings_change(user_add_change, &u);
    if (err) {
        shell_eprintf(sh, "not added: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    uint16_t uid = u.uid;
    shell_log_change(sh, "config: user added (%s, uid %u)", name, (unsigned)uid);
    shell_eprintf(sh, "added user %s (uid %u); 'key add %s <key>' trusts a key for it\n", name,
                  (unsigned)uid, name);
#if SOS_HAVE_FILES
    // The home and staging directory, on a card that is mounted and adopted; else the next
    // mount's (docs/design/permissions.md §5).
    if (sdcard_owners_user_added(uid, name) == FS_OK)
        shell_eprintf(sh, "home: %s/%s\n", CARD_HOME, name);
    else
        shell_eprintf(sh, "home: %s/%s, made at the next mount of an adopted card\n", CARD_HOME,
                      name);
#endif
}

static void user_del(shell_t *sh, const char *name) {
    int uid = config_user_find(settings(), name);       // for the files' words below
    user_change_t u = {.name = name};
    const char *err = settings_change(user_del_change, &u);
    if (err) {
        shell_eprintf(sh, "not removed: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    unsigned keys = u.keys;
    shell_log_change(sh, "config: user removed (%s), %u key%s with it", name, keys,
                     keys == 1 ? "" : "s");
    shell_eprintf(sh, "removed user %s", name);
    if (keys)
        shell_eprintf(sh, " and %u key%s listed for no one else", keys, keys == 1 ? "" : "s");
    shell_eprintf(sh, "\n");
    // Nothing runs on as them (docs/design/permissions.md §8). Their sessions end at sshd's next
    // pass, their key no longer listed for them (sshd_poll(), detach_poll()), and every job of
    // those shells with them, a mail command among them (mail runs only as a shell's job). A
    // `lua -b` script outlives its shell: stopped here. And the credential record anything late
    // may still hold (a job not yet ended, the script until it stops) becomes "nobody"'s.
#if SOS_HAVE_LUA
    if (uid > 0 && script_host_stop_user((uint16_t)uid))
        shell_eprintf(sh, "stopping %s's Lua script\n", name);
#endif
#if SOS_HAVE_NATIVE
    if (uid > 0 && native_stop_user((uint16_t)uid))
        shell_eprintf(sh, "stopping %s's native program\n", name);
#endif
#if SOS_HAVE_FILES
    // Their scheduled entries are removed, and the task running for them stopped (§8.1).
    if (uid > 0) {
        bool stopped;
        unsigned entries = cron_user_removed((uint16_t)uid, &stopped);
        if (entries)
            shell_eprintf(sh, "removed %u scheduled entr%s of %s%s\n", entries,
                          entries == 1 ? "y" : "ies", name, stopped ? " and stopped its task" : "");
        else if (stopped)
            shell_eprintf(sh, "stopped %s's scheduled task\n", name);
        files_cred_removed((uint16_t)uid);
    }
    // Every other record's groups are read again: the user is in none now (groups.md §3.1).
    files_cred_groups_changed();
#endif
    // The files stay (docs/design/permissions.md §5), shown by the uid's number from now on.
    shell_eprintf(sh, "files kept: %s/%s and whatever %s owned, shown as uid %d ('chown -R' "
                      "or 'rm -r' them)\n", CARD_HOME, name, name, uid);
    if (keys && !settings()->key_count)
        shell_eprintf(sh, "warning: no trusted keys left; SSH logins are no longer possible\n");
}

void user_command(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *name = sub ? strtok(NULL, " ") : NULL;
    bool extra = name && strtok(NULL, " ");
    if (!sub || !strcmp(sub, "list")) {
        if (name) {
            shell_eprintf(sh, "usage: user | user add <name> | user del <name>\n");
            shell_job_misused(sh);
            return;
        }
        user_list(sh);
    } else if ((!strcmp(sub, "add") || !strcmp(sub, "del")) && name && !extra) {
        if (!shell_require_root(sh))
            return;
        if (!strcmp(sub, "add"))
            user_add(sh, name);
        else
            user_del(sh, name);
    } else {
        shell_eprintf(sh, "usage: user | user add <name> | user del <name>\n");
        shell_job_misused(sh);
    }
}

// --- keys ----------------------------------------------------------------------------------------

static void print_key(shell_t *sh, unsigned index, const config_key_t *k) {
    char type[32], fp[64], users[USERS_TEXT_MAX], comment[sizeof(k->comment)];
    sshd_fingerprint(k->blob, k->len, fp, sizeof(fp));
    users_text(settings(), k, users, sizeof(users));
    termtext_line(comment, sizeof(comment) - 1, k->comment);
    shell_printf(sh, "%2u  %-20s %s  %s  %s\n", index + 1, config_key_type(k, type, sizeof(type)),
                 fp, users, comment);
}

// A key as the record of changes names it (users.md §8.4): its fingerprint and its comment, if it
// has one; never its number in the list, which changes when another key goes.
static void key_name(const config_key_t *k, char *out, size_t len) {
    char fp[64];
    sshd_fingerprint(k->blob, k->len, fp, sizeof(fp));
    snprintf(out, len, "%s%s%s", fp, k->comment[0] ? " " : "", k->comment);
}

static void key_list(shell_t *sh) {
    const sos_config_t *c = settings();
    if (!c->key_count) {
        shell_printf(sh, "no trusted keys: SSH logins are not possible\n");
        return;
    }
    for (unsigned i = 0; i < c->key_count; i++)
        print_key(sh, i, &c->keys[i]);
}

static const char *key_add_change(sos_config_t *cfg, void *key) {
    return config_key_add(cfg, key);
}

// Parse and add one authorized_keys line for the users in `users` (names, comma-separated; root
// among them). A key already trusted gains the users. Returns true if the key was added or
// gained a user.
bool key_add_line(shell_t *sh, const char *line, const char *users) {
    const sos_config_t *c = settings();
    config_key_t key;
    uint16_t uids[CONFIG_KEY_USERS_MAX];
    unsigned n = 0;
    char why[64];
    const char *err = parse_users(c, users, uids, &n, why, sizeof(why));
    if (!err)
        err = config_key_parse(line, &key);
    int had = err ? -1 : config_key_index(c, key.blob, key.len);
    config_key_t gained = {0};          // only its uids are used: the users the key didn't have
    for (unsigned i = 0; !err && i < n; i++)
        if (had < 0 || !config_key_has_user(&c->keys[had], uids[i]))
            gained.uids[gained.uid_count++] = uids[i];
    if (!err) {
        memcpy(key.uids, uids, n * sizeof(uids[0]));
        key.uid_count = (uint8_t)n;
    }
    if (!err && !gained.uid_count) {
        shell_eprintf(sh, "already trusted for these users; nothing changed\n");
        return true;
    }
    if (!err)
        err = settings_change(key_add_change, &key);
    if (err) {
        shell_eprintf(sh, "not added: %s\n", err);
        shell_job_failed(sh);
        return false;
    }
    int at = config_key_index(settings(), key.blob, key.len);
    shell_eprintf(sh, had >= 0 ? "already trusted, now listed for these users:\n" : "trusted:\n");
    print_key(sh, (unsigned)at, &settings()->keys[at]);
    // The log says whom the change concerned: the users this line gave the key.
    char names[USERS_TEXT_MAX];
    users_text(settings(), &gained, names, sizeof(names));
    char kname[CONFIG_KEY_COMMENT_MAX + 72];
    key_name(&settings()->keys[at], kname, sizeof(kname));
    // Whom it was for before which key: the end of a long record is what gives way (record.h).
    shell_log_change(sh, "config: trusted key %s for %s (%s)", had >= 0 ? "also listed" : "added",
                     names, kname);
    return true;
}

typedef struct { unsigned index; int uid; bool gone; } key_del_t;     // uid -1: for everyone

static const char *key_del_change(sos_config_t *cfg, void *arg) {
    key_del_t *d = arg;
    if (d->uid < 0)
        config_key_remove(cfg, d->index);
    else if (!config_key_remove_user(cfg, d->index, (uint16_t)d->uid, &d->gone))
        return "the key is not listed for that user";
    return NULL;
}

// `key add <users>` with no line: the users wait for the key that is pasted at the question. One
// question at a time (key_add() refuses a second while this one is open).
static char ask_users[USERS_TEXT_MAX];

static void on_key_line(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (answer && *answer)
        key_add_line(sh, answer, ask_users);
    else if (answer) {
        shell_eprintf(sh, "nothing added\n");
        shell_job_failed(sh);
    }
}

#define KEY_ADD_USAGE "usage: key add <users> [<line>], the users first: key add root,alice " \
                      "ssh-ed25519 AAAA... laptop\n"

static void key_add(shell_t *sh, char *rest) {
    const sos_config_t *c = settings();
    if (!rest) {
        shell_eprintf(sh, "%s", KEY_ADD_USAGE);
        shell_job_failed(sh);
        return;
    }
    const char *users = rest;
    while (*users == ' ')
        users++;
    size_t wl = strcspn(users, " ");
    const char *line = users + wl;
    while (*line == ' ')
        line++;
    // A key's type first: the `key add <line>` of before users. No user's name starts like one.
    if (!wl || config_key_type_word(users)) {
        shell_eprintf(sh, "%s", KEY_ADD_USAGE);
        shell_job_failed(sh);
        return;
    }
    if (wl >= sizeof(ask_users)) {      // longer than a list of 8 names
        shell_eprintf(sh, "not added: too many users\n");
        shell_job_failed(sh);
        return;
    }
    char list[USERS_TEXT_MAX];
    memcpy(list, users, wl);
    list[wl] = '\0';
    if (*line) {
        key_add_line(sh, line, list);
        return;
    }
    // Check the users before asking for a key to paste: a typo there is cheaper to find first.
    uint16_t uids[CONFIG_KEY_USERS_MAX];
    unsigned n;
    char why[64];
    const char *err = parse_users(c, list, uids, &n, why, sizeof(why));
    if (err) {
        shell_eprintf(sh, "not added: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    // The users wait in ask_users for the key: one asker (users.md §8.1), or a second `key add`
    // would give the first one's key to its own users.
    static const shell_answer_fn asking[] = {on_key_line};
    if (shell_question_taken(sh, "key add", SHELL_QUESTIONS(asking)))
        return;
    memcpy(ask_users, list, wl + 1);
    shell_ask(sh, "Paste the public key (e.g. ~/.ssh/id_ed25519.pub): ", false, on_key_line, NULL);
}

static void key_del(shell_t *sh, char *rest) {
    char *num = rest ? strtok(rest, " ") : NULL;
    char *user = num ? strtok(NULL, " ") : NULL;
    char *end = NULL;
    long n = num ? strtol(num, &end, 10) : 0;
    bool extra = user && strtok(NULL, " ");
    if (!num || *end || n < 1 || n > settings()->key_count || extra) {
        shell_eprintf(sh, "usage: key del <n> [<user>|+sudo], n as shown by 'key list'\n");
        shell_job_misused(sh);
        return;
    }
    const sos_config_t *c = settings();
    unsigned index = (unsigned)(n - 1);
    key_del_t del = {.index = index, .uid = -1};
    bool held;
    char kname[CONFIG_KEY_COMMENT_MAX + 72];
    key_name(&c->keys[index], kname, sizeof(kname));        // before it is gone
    if (!user) {
        char names[USERS_TEXT_MAX];
        users_text(c, &c->keys[index], names, sizeof(names));
        const char *why = settings_take_away(key_del_change, &del, &held);
        if (!shell_taken_away(sh, why, held))
            return;
        shell_log_change(sh, "config: trusted key removed, it was for %s (%s)", names, kname);
        shell_eprintf(sh, "removed key %ld\n", n);
    } else {
        del.uid = key_uid(c, user);
        bool sudo = config_key_has_user(&c->keys[index], CONFIG_UID_SUDO);
        if (del.uid < 0 || !config_key_has_user(&c->keys[index], (uint16_t)del.uid)) {
            shell_eprintf(sh, "key %ld is not listed for %s\n", n, user);
            shell_job_failed(sh);
            return;
        }
        const char *why = settings_take_away(key_del_change, &del, &held);
        if (!shell_taken_away(sh, why, held))
            return;
        bool gone = del.gone;
        // "+sudo" that went with the last user other than root.
        const char *too = sudo && !gone && del.uid != CONFIG_UID_SUDO &&
                          !config_key_has_user(&settings()->keys[index], CONFIG_UID_SUDO)
                              ? "," SUDO_MARK : "";
        shell_log_change(sh, "config: trusted key not listed for %s%s%s (%s)", user, too,
                         gone ? ", and removed" : "", kname);
        shell_eprintf(sh, "key %ld is no longer listed for %s%s%s\n", n, user, too,
                      gone ? ", and was removed (no user was left)" : "");
        if (!gone)
            return;
    }
    if (!c->key_count)
        shell_eprintf(sh, "warning: no trusted keys left; SSH logins are no longer possible\n");
}

void key_command(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *rest = sub ? strtok(NULL, "") : NULL;
    if (!sub || !strcmp(sub, "list")) {
        key_list(sh);
    } else if (!strcmp(sub, "add")) {
        if (!shell_require_root(sh))
            return;
        key_add(sh, rest);
    } else if (!strcmp(sub, "del")) {
        if (!shell_require_root(sh))
            return;
        key_del(sh, rest);
    } else {
        shell_eprintf(sh, "usage: key [list] | key add <users> [line] | key del <n> [user|+sudo]\n");
        shell_job_misused(sh);
    }
}

void ssh_command(shell_t *sh, char *args) { (void)args; sshd_status(sh); }

void attach_command(shell_t *sh, int argc, char **argv) {
    if (argc > 2) {
        shell_eprintf(sh, "usage: attach [d<n> | <n>]\n");
        shell_job_misused(sh);
        return;
    }
    sshd_attach(sh, argc == 2 ? argv[1] : NULL);
}

const shell_values_t attach_labels = SHELL_VALUES_INIT(sshd_attach_values);

// `key del <n>`: the trusted keys' numbers, as `key list` shows them, with their comments.
static void tab_key_numbers(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    const sos_config_t *c = settings();
    char n[4];
    for (unsigned i = 0; i < c->key_count; i++) {
        snprintf(n, sizeof(n), "%u", i + 1);
        fn(n, c->keys[i].comment, arg);
    }
}

// `key add <users>`, `user del <name>`: the users, root first (one name: Tab can't build a list).
static void tab_user_names(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    const sos_config_t *c = settings();
    char note[16];
    snprintf(note, sizeof(note), "uid 0");
    fn("root", note, arg);
    for (unsigned i = 0; i < c->user_count; i++) {
        snprintf(note, sizeof(note), "uid %u", (unsigned)c->users[i].uid);
        fn(c->users[i].name, note, arg);
    }
}

// `user del <name>`: the users besides root.
static void tab_other_users(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    const sos_config_t *c = settings();
    char note[16];
    for (unsigned i = 0; i < c->user_count; i++) {
        snprintf(note, sizeof(note), "uid %u", (unsigned)c->users[i].uid);
        fn(c->users[i].name, note, arg);
    }
}

static const shell_values_t key_numbers = SHELL_VALUES_INIT(tab_key_numbers);
const shell_values_t user_name_values = SHELL_VALUES_INIT(tab_user_names);
static const shell_values_t other_users = SHELL_VALUES_INIT(tab_other_users);

// The words Tab offers (shell.h).
#define END {0}
#define W(name) {name, NULL, 0}
const shell_word_t key_words[] = {
    W("list"), {"add", SHELL_VALUES_OF(user_name_values), SHELL_ROOT | SHELL_SAVES},
    {"del", SHELL_VALUES_OF(key_numbers), SHELL_ROOT}, END};
const shell_word_t user_words[] = {
    W("list"), {"add", NULL, SHELL_ROOT | SHELL_SAVES},
    {"del", SHELL_VALUES_OF(other_users), SHELL_ROOT | SHELL_SAVES}, END};
#undef W
#undef END
