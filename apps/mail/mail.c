// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail [read [<account>]] | add <account> | check <account> | accounts | remove <account> | sync <account> [<folder>] | drafts <account> | send <account> <draft>
//
// Mail as a program (docs/design/mail-program.md). It shows INBOX (reader.h), keeps the accounts' settings
// and syncs (account.h): INBOX and the folder the server marks as Sent, or the one that is named. It sends a draft (send.h) after a
// yes, which it reads from its input. The account's settings are the user's (settings.h); the password is their secret, which core 0
// sends: the program never has it. Ctrl-\ may end it anywhere, and outside the full screen Ctrl-C.

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "account.h"
#include "drafts.h"
#include "reader.h"
#include "send.h"
#include "settings.h"
#include "store.h"
#include "libscreen.h"

static const char *account;

static int failed(const char *what, const char *text) {         // what: ours
    fprintf(stderr, "mail: %s: %s\n", what, plain(text));
    return 1;
}
static int gone_wrong(void) {
    fprintf(stderr, "mail: %s\n", account_error());
    return 1;
}

static void say(void *arg, const char *line) {
    (void)arg;
    printf("%s\n", line);
    fflush(stdout);
}
static const account_ui_t on_terminal = { .say = say };

static int sync_account(const char *home, const char *only) {
    return account_sync(home, account, only, &on_terminal) ? 0 : gone_wrong();
}

// --- the accounts --------------------------------------------------------------------------------------

static int check_account(const char *home) {
    static settings_t s;
    unsigned folders;
    if (!account_check(home, account, &on_terminal, &s, &folders))
        return gone_wrong();
    printf("%s: logged in to %s:%u as %s: %u folders\n", account, s.imap, (unsigned)s.imap_port, s.user, folders);
    fflush(stdout);
    if (!s.smtp[0])
        return printf("%s: it can't send: its settings have no line \"smtp = name:port\"\n", account), 0;
    if (!send_check(home, account, &on_terminal))
        return fprintf(stderr, "mail: %s\n", send_error()), 1;
    printf("%s: logged in to %s:%u too: it can send, as %s\n", account, s.smtp, (unsigned)s.smtp_port, s.from);
    return 0;
}

// A line that is typed, without its end. False: there is none. One that can't be an answer (too long, a NUL in it) is "=".
static bool typed(char *to, size_t cap) {
    size_t n = 0;
    bool bad = false;
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        if (!c || n == cap - 1)
            bad = true;
        else if (c != '\r')
            to[n++] = (char)c;
    }
    to[n] = '\0';
    if (bad)
        strcpy(to, "=");
    return c != EOF || n;
}

static int list_drafts(const char *home) {
    static drafts_row_t row[DRAFTS_MAX];
    int n = drafts_list(home, account, row, DRAFTS_MAX);
    if (n < 0)
        return failed(account, strerror(errno));
    for (int i = 0; i < n; i++) {
        printf("%-9s %s%s", row[i].name, row[i].maybe ? "(maybe sent) " : "", row[i].to[0] ? row[i].to : "(to nobody yet)");
        if (row[i].more)
            printf(" +%u", row[i].more);
        printf("  %s\n", row[i].subject[0] ? plain(row[i].subject) : "(no subject)");
    }
    if (!n)
        printf("no drafts\n");
    return 0;
}

static int send_draft(const char *home, const char *draft) {
    char line[16];
    if (!drafts_name_ok(draft))
        return failed(draft, "that isn't a draft's name: a-z, 0-9, - and _, 32 at most"), 2;
    if (!send_make(home, account, draft))
        return fprintf(stderr, "mail: %s\n", send_error()), 1;
    send_show(&on_terminal);
    printf("Send? Type yes: ");
    fflush(stdout);
    if (!typed(line, sizeof line) || strcmp(line, "yes")) {
        send_drop();
        printf("Not sent; the draft is kept.\n");
        return 1;
    }
    switch (send_go(&on_terminal)) {
    case SEND_DONE:
        return 0;
    case SEND_MAYBE:
        fprintf(stderr, "mail: it may have been sent: it went, but the server's answer didn't come (%s)\n"
                        "mail: look into Sent before sending it again; the draft is kept and marked\n", send_error());
        return 1;
    default:
        fprintf(stderr, "mail: not sent: %s\nmail: the draft is kept\n", send_error());
        return 1;
    }
}

// An answer as a line of the settings, put behind the others and looked at with them; "-" is no line, if there may be none. False: no answer, or it was wrong too often.
static bool ask(const char *question, const char *key, const char *other, bool none, char *text, size_t cap) {
    static settings_t s;
    char line[256];
    size_t n = strlen(text);
    for (int i = 0; i < 3; i++) {
        unsigned at;
        printf("%s: ", question);
        fflush(stdout);
        if (!typed(line, sizeof line))
            return putchar('\n'), false;
        if (!strcmp(line, "=")) {
            printf("that can't be an answer\n");
            continue;
        }
        const char *value = line[strspn(line, " \t")] ? line : other;
        if (none && !strcmp(value, "-"))
            return true;
        if (snprintf(text + n, cap - n, "%s = %s\n", key, value) < (int)(cap - n)) {
            const char *bad = settings_parse(account, text, strlen(text), &s, &at);
            if (!bad || !at)            // a line that is still missing is no fault of this one
                return true;
            printf("%s\n", bad);
        }
        text[n] = '\0';
    }
    return false;
}

// Mail that is here from an account of this name: another mailbox's flags and deletes would be sent for the new one's messages.
static bool take_over(const char *home) {
    char mail[STORE_PATH], state[STORE_PATH], line[16];
    struct stat st;
    snprintf(mail, sizeof mail, "%s/%s", home, account);
    snprintf(state, sizeof state, "%s/_state/%s", home, account);
    if (stat(mail, &st) < 0 && stat(state, &st) < 0)
        return true;
    printf("There is mail here from an account of this name. Is this the same mailbox? [y/N] ");
    fflush(stdout);
    if (typed(line, sizeof line) && (!strcmp(line, "y") || !strcmp(line, "Y")))
        return true;
    printf("Not added. Take another name, or remove that mail: rm -r %s %s\n", mail, state);
    return false;
}

static int add_account(const char *home) {
    static char text[SETTINGS_FILE_MAX + 1];
    static settings_t s;
    char path[STORE_PATH];
    unsigned at;
    struct stat st;
    snprintf(path, sizeof path, "%s/_accounts/%s", home, account);
    if (stat(path, &st) == 0)
        return failed(account, "there is an account of that name");
    if (!take_over(home))
        return 1;
    char smtp[72] = "-", question[160];
    bool ok = ask("IMAP server (name, or name:port)", "imap", "", false, text, sizeof text) &&
              ask("User name", "user", "", false, text, sizeof text);
    if (ok && settings_parse(account, text, strlen(text), &s, &at) == NULL && !strncmp(s.imap, "imap.", 5))
        snprintf(smtp, sizeof smtp, "smtp.%s", s.imap + 5);
    snprintf(question, sizeof question, "Server that sends (name, or name:port; - for none) [%s]", smtp);
    ok = ok && ask(question, "smtp", smtp, true, text, sizeof text);
    settings_parse(account, text, strlen(text), &s, &at);
    if (ok && s.smtp[0] && !s.from[0])
        ok = ask("Your address", "from", "", false, text, sizeof text);
    if (!ok || !ask("Messages to keep per folder [500]", "cap", "500", false, text, sizeof text))
        return failed(account, "not added");
    const char *bad = settings_parse(account, text, strlen(text), &s, &at);
    if (bad)
        return failed(account, bad);
    snprintf(path, sizeof path, "%s/_accounts", home);
    if (!store_make_dirs(path))
        return failed(path, strerror(errno));
    snprintf(path, sizeof path, "%s/_accounts/%s", home, account);
    if (!store_write(path, (const uint8_t *)text, strlen(text)))
        return failed(path, strerror(errno));
    printf("Added. The password is kept by SOS, which asks for it:\n    secret add %s %s:%u", s.secret, s.imap, (unsigned)s.imap_port);
    if (s.smtp[0])
        printf(" %s:%u", s.smtp, (unsigned)s.smtp_port);
    printf("\nThen: mail check %s\n", account);
    return 0;
}

// The reader, for this account or for the only one.
static int read_mail(const char *home) {
    static char only[24];
    char path[STORE_PATH];
    unsigned n = 0;
    if (!account[0]) {
        snprintf(path, sizeof path, "%s/_accounts", home);
        DIR *d = opendir(path);
        for (struct dirent *e; d && (e = readdir(d));)
            if (settings_name_ok(e->d_name) && !n++)
                strcpy(only, e->d_name);
        if (d)
            closedir(d);
        if (!n)
            return fprintf(stderr, "mail: there is no account: mail add <account>\n"), 1;
        if (n > 1)
            return fprintf(stderr, "mail: there are several accounts: mail read <account>\n"), 1;
        account = only;
    }
    static settings_t s;
    if (!account_settings(home, account, &s))
        return gone_wrong();
    const char *bad = reader_run(home, account);
    return ui_interrupted() ? 130 : bad ? failed(account, bad) : 0;
}

static int list_accounts(const char *home) {
    static settings_t s;
    char path[STORE_PATH];
    unsigned n = 0;
    int status = 0;
    snprintf(path, sizeof path, "%s/_accounts", home);
    DIR *d = opendir(path);
    if (!d && errno != ENOENT)
        return failed(path, strerror(errno));
    for (struct dirent *e; d && (e = readdir(d));) {
        if (!settings_name_ok(e->d_name))
            continue;
        account = e->d_name;
        n++;
        if (!account_settings(home, account, &s))
            status = gone_wrong();
        else {
            printf("%-16s %s:%u  %s  secret %s  %u messages per folder\n", account, s.imap, (unsigned)s.imap_port, s.user, s.secret, s.cap);
            if (s.smtp[0])
                printf("%-16s sends by %s:%u%s as %s\n", "", s.smtp, (unsigned)s.smtp_port, s.starttls ? " (STARTTLS)" : "", s.from);
        }
    }
    if (d)
        closedir(d);
    if (!n)
        printf("no accounts: mail add <account>\n");
    return status;
}

// The settings only: the mail may be what somebody wants to keep.
static int remove_account(const char *home) {
    static settings_t s;
    char path[STORE_PATH];
    struct stat st;
    bool known = account_settings(home, account, &s) || !gone_wrong();        // which says what is wrong with them
    snprintf(path, sizeof path, "%s/_accounts/%s", home, account);
    if (unlink(path) < 0)
        return errno == ENOENT ? 1 : failed(account, strerror(errno));
    printf("Removed. Its secret stays until: secret remove %s\n", known ? s.secret : "<name>");
    snprintf(path, sizeof path, "%s/%s", home, account);
    if (stat(path, &st) == 0)
        printf("Its mail stays here until: rm -r %s %s/_state/%s\n", path, home, account);
    return 0;
}

int main(int argc, char **argv) {
    static const struct { const char *name; int least, most; } commands[] = {
        { "add", 3, 3 }, { "check", 3, 3 }, { "accounts", 2, 2 }, { "remove", 3, 3 }, { "sync", 3, 4 }, { "send", 4, 4 }, { "drafts", 3, 3 }, { "read", 2, 3 },
    };
    enum { N = sizeof commands / sizeof *commands };
    unsigned which = argc < 2 ? N - 1 : 0;
    while (argc > 1 && which < N && strcmp(argv[1], commands[which].name))
        which++;
    if (which == N || (argc > 1 && argc < commands[which].least) || argc > commands[which].most) {
        fprintf(stderr, "usage: mail [read [<account>]]\n       mail add <account>\n       mail check <account>\n       mail accounts\n"
                        "       mail remove <account>\n       mail sync <account> [<folder>]\n       mail drafts <account>\n       mail send <account> <draft>\n");
        return 2;
    }
    account = argc > 2 ? argv[2] : "";
    if (argc > 2 && !settings_name_ok(account))
        return failed(account, "that isn't an account's name: a-z, 0-9 and -, 16 at most"), 2;
    // The user's mail is by number: the home directory's owner is this user.
    struct stat st;
    const char *home = getenv("HOME");
    if (!home || stat(home, &st) < 0)
        return failed("HOME", home ? strerror(errno) : "it isn't set");
    static char mail[64];
    snprintf(mail, sizeof mail, "/var/mail/%u", (unsigned)st.st_uid);
    switch (which) {
    case 0:  return add_account(mail);
    case 1:  return check_account(mail);
    case 2:  return list_accounts(mail);
    case 3:  return remove_account(mail);
    case 4:  return sync_account(mail, argc > 3 ? argv[3] : NULL);
    case 5:  return send_draft(mail, argv[3]);
    case 6:  return list_drafts(mail);
    default: return read_mail(mail);
    }
}
