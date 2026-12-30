// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `group` and `id` commands (docs/design/groups.md §7). Groups are kept in the configuration
// like users (config.c), and root alone changes them: the list and `id` are open to everyone.
// The file system's access test counts a user's groups (§3.1): every change refreshes the
// credentials in place (files_cred_groups_changed()), so it counts at the next check (§6).

#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/settings.h"
#if SOS_HAVE_FILES
#include "files/files.h"
#endif
#if SOS_HAVE_LUA
#include "script/script_host.h"
#endif
#include "shell/options.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "ssh/ssh_cmd.h"

#define GROUP_USAGE "usage: group | group add <name> | group del <name> | group join <group> " \
                    "<user>... | group leave <group> <user>...\n"

// The names of a group's members, comma-separated, in the order they joined (7 x 17 bytes fit).
#define MEMBERS_TEXT_MAX (CONFIG_GROUP_MEMBERS_MAX * (CONFIG_USER_NAME_MAX + 1) + 1)

static void members_text(const sos_config_t *c, const config_group_t *g, char *buf, size_t buflen) {
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned i = 0; i < g->member_count && n + 1 < buflen; i++) {
        const char *name = config_user_name(c, g->members[i]);
        n += (size_t)snprintf(buf + n, buflen - n, "%s%s", i ? "," : "", name ? name : "?");
        if (n >= buflen)
            n = buflen - 1;
    }
}

// A change of groups counts at once for every new check (§6): the credentials are read again.
static void groups_changed(void) {
#if SOS_HAVE_FILES
    files_cred_groups_changed();
#endif
}

static void group_list(shell_t *sh) {
    const sos_config_t *c = settings();
    if (!c->group_count) {
        shell_printf(sh, "no groups: 'group add <name>' makes one\n");
        return;
    }
    shell_printf(sh, "%-12s %5s  %s\n", "group", "gid", "members");
    for (unsigned i = 0; i < c->group_count; i++) {
        const config_group_t *g = &c->groups[i];
        char members[MEMBERS_TEXT_MAX];
        members_text(c, g, members, sizeof(members));
        if (members[0])
            shell_printf(sh, "%-12s %5u  %s\n", g->name, (unsigned)g->gid, members);
        else
            shell_printf(sh, "%-12s %5u\n", g->name, (unsigned)g->gid);
    }
}

typedef struct {
    const char *name;
    uint16_t gid;
    const uint16_t *uids;
    unsigned n, bad;
} group_change_t;

static const char *add_change(sos_config_t *cfg, void *arg) {
    group_change_t *g = arg;
    return config_group_add(cfg, g->name, &g->gid);
}

static const char *del_change(sos_config_t *cfg, void *arg) {
    return config_group_remove(cfg, arg);
}

static const char *join_change(sos_config_t *cfg, void *arg) {
    group_change_t *g = arg;
    return config_group_join(cfg, g->name, g->uids, g->n, &g->bad);
}

static const char *leave_change(sos_config_t *cfg, void *arg) {
    group_change_t *g = arg;
    return config_group_leave(cfg, g->name, g->uids, g->n, &g->bad);
}

static void group_add(shell_t *sh, const char *name) {
    // After `config reset` the ids start over, and one that had a user or a group may still be on
    // the card's files: a new group with that gid would open them, with group bits, to its
    // members. Until the board restarts no gid is given out (`user add` has its own gate, by its
    // credential record). `group join` makes no id and needs no gate.
    if (settings_was_reset()) {
        shell_eprintf(sh, "not added: the configuration was reset in this run: restart the board "
                          "first\n");
        shell_job_failed(sh);
        return;
    }
    group_change_t g = {.name = name};
    const char *err = settings_change(add_change, &g);
    if (err) {
        shell_eprintf(sh, "not added: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    uint16_t gid = g.gid;
    groups_changed();
    shell_log_change(sh, "config: group added (%s, gid %u)", name, (unsigned)gid);
    shell_eprintf(sh, "added group %s (gid %u); 'group join %s <user>' adds members\n", name,
                  (unsigned)gid, name);
}

static void group_del(shell_t *sh, const char *name) {
    int gid = config_group_find(settings(), name);      // for the words below
    unsigned members = 0;
    for (unsigned i = 0; gid >= 0 && i < settings()->group_count; i++)
        if (settings()->groups[i].gid == gid)
            members = settings()->groups[i].member_count;
    const char *err = settings_change(del_change, (void *)(uintptr_t)name);
    if (err) {
        shell_eprintf(sh, "not removed: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    groups_changed();
    shell_log_change(sh, "config: group removed (%s, gid %d), %u member%s", name, gid, members,
                     members == 1 ? "" : "s");
    shell_eprintf(sh, "removed group %s\n", name);
    // The files stay (as a removed user's do), shown by the gid's number from now on.
    shell_eprintf(sh, "files kept: those with group %s are shown as gid %d ('chown -R' them)\n",
                  name, gid);
}

// `group join <group> <user>...` and `group leave ...`: the users by name, the first one given
// and the others still in the line's words; all checked before any is changed
// (config_group_join()).
static void group_change(shell_t *sh, const char *group, char *first, bool join) {
    const sos_config_t *c = settings();
    const char *verb = join ? "joined" : "left";
    uint16_t uids[CONFIG_MAX_USERS];
    const char *names[CONFIG_MAX_USERS];
    unsigned n = 0;
    if (config_group_find(c, group) < 0) {
        shell_eprintf(sh, "not changed: no group %s (make one with 'group add')\n", group);
        shell_job_failed(sh);
        return;
    }
    for (char *name = first; name; name = strtok(NULL, " ")) {
        int uid = config_user_find(c, name);
        if (uid < 0) {
            shell_eprintf(sh, "not changed: no user %s (make one with 'user add')\n", name);
            shell_job_failed(sh);
            return;
        }
        if (n == CONFIG_MAX_USERS) {
            shell_eprintf(sh, "not changed: too many users\n");
            shell_job_failed(sh);
            return;
        }
        names[n] = name;
        uids[n++] = (uint16_t)uid;
    }
    group_change_t g = {.name = group, .uids = uids, .n = n, .bad = n};
    bool held = false;
    const char *err = join ? settings_change(join_change, &g)
                           : settings_take_away(leave_change, &g, &held);
    if (held) {
        shell_taken_away(sh, err, held);
    } else if (err) {
        if (g.bad < n)
            shell_eprintf(sh, "not changed: %s: %s\n", names[g.bad], err);
        else
            shell_eprintf(sh, "not changed: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    groups_changed();
    char list[MEMBERS_TEXT_MAX];
    size_t at = 0;
    list[0] = '\0';
    for (unsigned i = 0; i < n && at + 1 < sizeof(list); i++) {
        at += (size_t)snprintf(list + at, sizeof(list) - at, "%s%s", i ? "," : "", names[i]);
        if (at >= sizeof(list))
            at = sizeof(list) - 1;
    }
    shell_log_change(sh, "config: group %s: %s %s", group, join ? "joined by" : "left by", list);
    shell_eprintf(sh, "%s %s %s\n", list, verb, group);
#if SOS_HAVE_LUA
    // A change counts at a runtime's next start; what runs keeps running (§6).
    if (!join)
        for (unsigned i = 0; i < n; i++)
            if (script_host_user_running(uids[i]))
                shell_eprintf(sh, "%s still has a script running (ps, kill)\n", names[i]);
#endif
}

void group_command(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *name = sub ? strtok(NULL, " ") : NULL;
    if (!sub || !strcmp(sub, "list")) {
        if (name) {
            shell_eprintf(sh, GROUP_USAGE);
            shell_job_failed(sh);
            return;
        }
        group_list(sh);
    } else if ((!strcmp(sub, "add") || !strcmp(sub, "del")) && name && !strtok(NULL, " ")) {
        if (!shell_require_root(sh))
            return;
        if (!strcmp(sub, "add"))
            group_add(sh, name);
        else
            group_del(sh, name);
    } else if ((!strcmp(sub, "join") || !strcmp(sub, "leave")) && name) {
        char *first = strtok(NULL, " ");        // at least one user after the group's name
        if (!first) {
            shell_eprintf(sh, GROUP_USAGE);
            shell_job_failed(sh);
            return;
        }
        if (!shell_require_root(sh))
            return;
        group_change(sh, name, first, !strcmp(sub, "join"));
    } else {
        shell_eprintf(sh, GROUP_USAGE);
        shell_job_failed(sh);
    }
}

// --- id ------------------------------------------------------------------------------------------

// "1000(alice)", or the bare number for a uid or gid that nobody has.
static void print_id(shell_t *sh, unsigned id, const char *name) {
    if (name)
        shell_printf(sh, "%u(%s)", id, name);
    else
        shell_printf(sh, "%u", id);
}

// The user's name: "nobody" for the unprivileged identity (files_user_name()), NULL if none.
static const char *id_name(const sos_config_t *c, uint16_t uid) {
    return uid == SHELL_UID_NOBODY ? "nobody" : config_user_name(c, uid);
}

// `uid=1000(alice) gid=1000(alice) groups=1000(alice),1002(dev)`: a user's gid is their uid, and
// their groups follow it (docs/design/groups.md §3).
static void id_print(shell_t *sh, uint16_t uid) {
    const sos_config_t *c = settings();
    uint16_t gids[CONFIG_MAX_GROUPS];
    unsigned n = uid == SHELL_UID_NOBODY ? 0 : config_user_groups(c, uid, gids);
    shell_printf(sh, "uid=");
    print_id(sh, uid, id_name(c, uid));
    shell_printf(sh, " gid=");
    print_id(sh, uid, id_name(c, uid));
    shell_printf(sh, " groups=");
    print_id(sh, uid, id_name(c, uid));
    for (unsigned i = 0; i < n; i++) {
        shell_printf(sh, ",");
        print_id(sh, gids[i], config_group_name(c, gids[i]));
    }
    shell_printf(sh, "\n");
}

void id_command(shell_t *sh, char *args) {
    char *name = args ? strtok(args, " ") : NULL;
    if (name && strtok(NULL, " ")) {
        shell_eprintf(sh, "usage: id [<user>]\n");
        shell_job_misused(sh);
        return;
    }
    if (!name) {
        id_print(sh, shell_uid(sh));
        return;
    }
    int uid = config_user_find(settings(), name);
    if (uid < 0) {
        shell_eprintf(sh, "id: %s: no such user\n", name);
        shell_job_failed(sh);
        return;
    }
    id_print(sh, (uint16_t)uid);
}

// `whoami`: the user commands act as, root under sudo.
void whoami_command(shell_t *sh, int argc, char **argv) {
    if (argc > 1) {
        shell_eprintf(sh, "whoami: %s: not expected\nusage: whoami\n", argv[1]);
        shell_job_misused(sh);
        return;
    }
    const char *name = id_name(settings(), shell_uid(sh));
    if (!name) {
        shell_eprintf(sh, "whoami: no user has the uid %u\n", (unsigned)shell_uid(sh));
        shell_job_failed(sh);
        return;
    }
    shell_printf(sh, "%s\n", name);
}

// A user's groups by name, their own first.
static void groups_print(shell_t *sh, uint16_t uid) {
    const sos_config_t *c = settings();
    uint16_t gids[CONFIG_MAX_GROUPS];
    unsigned n = uid == SHELL_UID_NOBODY ? 0 : config_user_groups(c, uid, gids);
    const char *name = id_name(c, uid);
    if (name)
        shell_printf(sh, "%s", name);
    else
        shell_printf(sh, "%u", (unsigned)uid);
    for (unsigned i = 0; i < n; i++) {
        name = config_group_name(c, gids[i]);
        if (name)
            shell_printf(sh, " %s", name);
        else
            shell_printf(sh, " %u", (unsigned)gids[i]);
    }
    shell_printf(sh, "\n");
}

// `groups [<user>...]`: without a user, those of the shell; else a line each, "alice : alice dev".
void groups_command(shell_t *sh, int argc, char **argv) {
    options_t o;
    options_begin(&o, argc, argv, "");
    if (options_next(&o) == OPTIONS_BAD) {
        shell_eprintf(sh, "groups: %s\nusage: groups [<user>...]\n", o.why);
        shell_job_misused(sh);
        return;
    }
    if (argc > SHELL_WORDS_MAX) {           // a pattern's names: more than one go has room to print
        shell_eprintf(sh, "groups: too many users\nusage: groups [<user>...]\n");
        shell_job_misused(sh);
        return;
    }
    if (o.at == argc)
        groups_print(sh, shell_uid(sh));
    for (int i = o.at; i < argc; i++) {
        int uid = config_user_find(settings(), argv[i]);
        if (uid < 0) {
            shell_eprintf(sh, "groups: %s: no such user\n", argv[i]);
            shell_job_failed(sh);
            continue;
        }
        shell_printf(sh, "%s : ", argv[i]);
        groups_print(sh, (uint16_t)uid);
    }
}

// --- Tab -----------------------------------------------------------------------------------------

// `group del|join|leave <group>`: the groups.
static void tab_group_names(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    const sos_config_t *c = settings();
    char note[16];
    for (unsigned i = 0; i < c->group_count; i++) {
        snprintf(note, sizeof(note), "gid %u", (unsigned)c->groups[i].gid);
        fn(c->groups[i].name, note, arg);
    }
}

static const shell_values_t group_names = SHELL_VALUES_INIT(tab_group_names);

#define END {0}
#define W(name) {name, NULL, 0}
const shell_word_t group_words[] = {
    W("list"), {"add", NULL, SHELL_ROOT | SHELL_SAVES},
    {"del", SHELL_VALUES_OF(group_names), SHELL_ROOT},
    {"join", SHELL_VALUES_OF(group_names), SHELL_ROOT},
    {"leave", SHELL_VALUES_OF(group_names), SHELL_ROOT}, END};
#undef W
#undef END
