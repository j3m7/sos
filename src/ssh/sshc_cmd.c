// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The commands of the SSH client (see sshc_cmd.h).

#include "ssh/sshc_cmd.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/health.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "ssh/ssh_cmd.h"
#include "ssh/sshc_known.h"
#include "ssh/sshc_run.h"
#include "ssh/sshc_shell.h"
#include "ssh/sshd.h"
#if SOS_HAVE_FILES
#include "files/sdcard.h"
#include "ssh/sshc_files.h"
#include "ssh/sshc_keybase.h"
#endif

#define STEP_US 5000

void sshc_help(shell_t *sh) {
    shell_printf(sh, "ssh [<user>@]<host> [<command>]  a shell on another machine, or one command\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "ssh-keygen        make your key for logging in to other machines; known hosts\n");
#endif
}

// --- ssh <host> <command> ------------------------------------------------------------------------

typedef struct {
    size_t have, at;                    // bytes in buf, and how many of them are written
    bool err;                           // they are error output
    char buf[1024];
} exec_t;

static void exec_done(void *arg) {
    heap_release(HEAP_NET, arg);
}

static bool exec_work(shell_t *sh, sshc_t *c, sshc_state_t state, void *arg) {
    exec_t *x = arg;
    sshc_eof(c);                        // no input for it
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (x->at == x->have) {
            x->at = 0;
            x->have = sshc_read(c, x->buf, sizeof(x->buf), &x->err);
            if (!x->have) {
                state = sshc_poll(c);
                if (state == SSHC_READY) {
                    sshc_run_wait(sh, c);
                    return true;
                }
                if (state == SSHC_FAILED) {
                    shell_eprintf(sh, "ssh: %s\n", sshc_error(c));
                    shell_job_failed(sh);
                    return false;
                }
                int status = sshc_exit_status(c);
                if (status < 0)
                    shell_eprintf(sh, "ssh: the command ended without a status\n");
                else if (status)
                    shell_eprintf(sh, "ssh: the command's status is %d\n", status);
                if (status < 0)
                    shell_job_failed(sh);
                else if (status)                // the command there ended by itself
                    shell_job_failed_whole(sh);
                return false;
            }
        }
        size_t n = x->have - x->at, space = sshc_run_room(sh, x->err);
        if (!space) {
            shell_job_wait_room(sh, time_us_64() + SHELL_WAIT_MAX_US);
            return true;
        }
        if (n > space)
            n = space;
        if (x->err)
            shell_ewrite(sh, x->buf + x->at, n);
        else
            shell_write(sh, x->buf + x->at, n);
        x->at += n;
    }
    shell_job_ready(sh);
    return true;
}

static void ssh_usage(shell_t *sh, const char *why) {
    if (why)
        shell_eprintf(sh, "ssh: %s\n", why);
    shell_eprintf(sh, "usage: ssh [-p <port>] [-l <user>] [<user>@]<host> [<command>...]  (man ssh)\n"
                      "       ssh -O exit    end the board's outgoing connection\n"
                      "       ssh    the SSH server's status\n");
    shell_job_misused(sh);
}

static void ssh_run(shell_t *sh, int argc, char **argv) {
    if (argc < 2) {
        ssh_command(sh, NULL);
        sshc_run_show(sh);
        return;
    }
    if (!strncmp(argv[1], "-O", 2)) {   // OpenSSH's, for a connection that is open already
        if (argc == 3 && !strcmp(argv[1], "-O") && !strcmp(argv[2], "exit"))
            sshc_run_end(sh);
        else
            ssh_usage(sh, "-O takes the word 'exit', and nothing after it");
        return;
    }
    static const char *const no_value = "that option needs a value";
    sshc_start_t s = {.cmd = "ssh", .what = SSHC_EXEC, .work = exec_work, .done = exec_done};
    const char *user = NULL, *err = NULL;
    uint16_t port = 22;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && !err; i++) {
        char o = argv[i][1];
        if (o != 'p' && o != 'l') {
            ssh_usage(sh, "unknown option");
            return;
        }
        const char *v = argv[i][2] ? argv[i] + 2 : ++i < argc ? argv[i] : NULL;
        if (!v)
            err = no_value;
        else if (o == 'l')
            err = sshc_user_check(user = v, strlen(v));
        else if (!sshc_port_parse(v, &port))
            err = "a port is 1 to 65535";
    }
    if (!err && i >= argc)
        err = "which host?";
    if (!err)
        err = sshc_target_parse(argv[i], strlen(argv[i]), &s.to);
    if (!err && ++i >= argc) {
        s.to.port = port;
        if (user)
            snprintf(s.to.user, sizeof(s.to.user), "%s", user);
        sshc_shell(sh, &s.to);
        return;
    }
    size_t n = 0;
    for (; !err && i < argc; i++) {
        int k = snprintf(s.command + n, sizeof(s.command) - n, "%s%s", n ? " " : "", argv[i]);
        if (k < 0 || (n += (size_t)k) >= sizeof(s.command))
            err = "the command is too long (255 bytes)";
    }
    if (!err && !n)
        err = "the command is empty";
    if (err) {
        ssh_usage(sh, err);
        return;
    }
    s.to.port = port;
    if (user)
        snprintf(s.to.user, sizeof(s.to.user), "%s", user);
    s.arg = heap_zalloc(HEAP_NET, sizeof(exec_t));
    if (!s.arg) {
        shell_eprintf(sh, "ssh: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    sshc_run(sh, &s);
}

// --- ssh-keygen ----------------------------------------------------------------------------------

#if SOS_HAVE_FILES
static void keygen_failed(shell_t *sh, const char *what, const char *why) {
    shell_eprintf(sh, "ssh-keygen: %s%s%s\n", what, what[0] ? ": " : "", why);
    shell_job_failed(sh);
}

static void print_key(shell_t *sh, const sshc_key_t *k) {
    uint8_t blob[SSHC_BLOB_LEN];
    char print[64];
    sshc_key_blob(k->pub, blob);
    sshd_fingerprint(blob, sizeof(blob), print, sizeof(print));
    shell_printf(sh, "%s %s (ED25519)\n", print, k->comment);
}

static void print_public(shell_t *sh, const sshc_key_t *k) {
    char line[SSHC_PUB_MAX];
    sshc_key_public(k, line);
    shell_printf(sh, "%s\n", line);
}

static void make_key(shell_t *sh, const sshc_place_t *p, bool replace) {
    sshc_key_t k;
    bool there;
    const char *why = sshc_key_load(p, &k, &there);
    if (there && !replace) {
        keygen_failed(sh, p->key, "there is a key already (-y shows it; -f makes a new one in its "
                                  "place, and servers won't take the old one from here again)");
        return;
    }
    if (!there && why) {
        keygen_failed(sh, p->key, why);
        return;
    }
    const char *check = health_keys_ready(HEALTH_GATE_KEYS);
    if (check) {
        shell_eprintf(sh, "ssh-keygen: health check %s failed: no key is made (see 'health')\n", check);
        shell_job_failed(sh);
        return;
    }
    char comment[SSHC_COMMENT_MAX + 1];
    snprintf(comment, sizeof(comment), "%s@%s", shell_user(sh), settings()->hostname);
    why = sshc_keybase_make(p->uid, comment, &k);
    if (!why)
        why = sshc_key_store(sh, p, &k);
    if (why) {
        keygen_failed(sh, p->key, why);
        return;
    }
    shell_log_change(sh, "ssh-keygen: %s %s", there ? "replaced" : "made", p->key);
    shell_eprintf(sh, "Made %s, sealed for this board. Add this line to ~/.ssh/authorized_keys on "
                  "each machine\nto log in to (or 'key add' it on another SOS board):\n", p->key);
    print_public(sh, &k);
}

static void show_line(shell_t *sh, unsigned number, const char *line) {
    (void)number;
    shell_write(sh, line, strlen(line));
    shell_write(sh, "\n", 1);
}

// -F and -R: the lines that name a host.
static void known(shell_t *sh, const sshc_place_t *p, char *host, bool forget) {
    sshc_target_t t;
    uint16_t port = 22;
    char *at = host, *colon = strrchr(host, ':');
    if (host[0] == '[') {               // "[host]:port", as the file and the messages have it
        char *end = strchr(host, ']');
        if (end && (end[1] == ':' || !end[1])) {
            at++;
            colon = end[1] ? end + 1 : NULL;
            *end = '\0';
        }
    }
    const char *why = NULL;
    if (colon) {
        if (!sshc_port_parse(colon + 1, &port))
            why = "a port is 1 to 65535";
        *colon = '\0';
    }
    if (!why)
        why = sshc_target_parse(at, strlen(at), &t);
    if (!why && t.user[0])
        why = "a host, without a user";
    if (why) {
        keygen_failed(sh, "", why);
        return;
    }
    char name[KNOWN_NAME_MAX + 1];
    unsigned lines;
    known_name(t.host, port, name);
    why = sshc_known_edit(sh, p, name, forget ? NULL : show_line, &lines);
    if (why) {
        keygen_failed(sh, p->known, why);
        return;
    }
    if (!lines) {
        keygen_failed(sh, p->known, "that host isn't there");
        return;
    }
    if (forget) {
        shell_log_change(sh, "ssh-keygen: forgot the key of %s", name);
        shell_eprintf(sh, "%s: %u line%s taken out: the next connection asks about its key\n", name,
                      lines, lines == 1 ? "" : "s");
    }
}

static void keygen(shell_t *sh, int argc, char **argv) {
    char o = argc > 1 && argv[1][0] == '-' && argv[1][1] && !argv[1][2] ? argv[1][1] : 0;
    bool make = argc == 1 || (argc == 2 && o == 'f');
    bool show = argc == 2 && (o == 'y' || o == 'l');
    bool host = argc == 3 && (o == 'F' || o == 'R');
    if (!make && !show && !host) {
        shell_eprintf(sh, "usage: ssh-keygen [-f | -y | -l | -F <host>[:<port>] | -R "
                          "<host>[:<port>]]  (man ssh-keygen)\n");
        shell_job_misused(sh);
        return;
    }
    sshc_place_t p;
    bool said;
    const char *why = sshc_place(sh, &p, &said);
    if (why) {
        if (said)
            shell_job_failed(sh);
        else
            keygen_failed(sh, "", why);
        return;
    }
    if (make) {
        make_key(sh, &p, o == 'f');
        return;
    }
    if (host) {
        known(sh, &p, argv[2], o == 'R');
        return;
    }
    sshc_key_t k;
    bool there;
    why = sshc_key_load(&p, &k, &there);
    if (!there && !why)
        why = "there is no key yet ('ssh-keygen' makes one)";
    if (why)
        keygen_failed(sh, p.key, why);
    else if (o == 'y')
        print_public(sh, &k);
    else
        print_key(sh, &k);
}

static const shell_word_t keygen_words[] = {
    {"-f", NULL, 0}, {"-y", NULL, 0}, {"-l", NULL, 0}, {"-F", NULL, 0}, {"-R", NULL, 0},
    {NULL, NULL, 0},
};
#endif

const shell_cmd_t sshc_commands[] = {
    {"ssh", NULL, ssh_run, NULL, 0},
#if SOS_HAVE_FILES
    {"ssh-keygen", NULL, keygen, keygen_words, 0},
#endif
    {0},
};
