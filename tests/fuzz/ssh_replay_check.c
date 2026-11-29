// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH targets' seeds still get as far as their names say: seed-login-* logs in to a shell,
// seed-sftp-* to SFTP, seed-auth-* has a key accepted but no session, seed-none-* has no key
// accepted. fuzz_ssh's are recorded sessions: one that stops replaying (wolfSSH, its settings
// or ssh_server.c changed what the server sends, so the client's recorded keys and signature
// no longer fit) fails here; record them again (tests/fuzz/record-ssh.sh). With --logged-in,
// the seeds are fuzz_sftp's (messages after login, ssh_server_replay_logged_in), written by
// tests/fuzz/seeds.py.
//
//   ssh_replay_check [--logged-in] <dir>

#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ssh_replay.h"

int main(int argc, char **argv) {
    bool logged_in = argc == 3 && !strcmp(argv[1], "--logged-in");
    if (argc != 2 + logged_in)
        return 2;
    const char *dir = argv[argc - 1];
    ssh_server_init();
    DIR *d = opendir(dir);
    if (!d) {
        perror(dir);
        return 1;
    }
    static const struct { const char *prefix; ssh_served_t want; } kinds[] = {
        {"seed-none-", SSH_SERVED_NONE}, {"seed-auth-", SSH_SERVED_AUTH},
        {"seed-login-", SSH_SERVED_LOGIN},
        {"seed-sftp-", SSH_SERVED_SFTP},
    };
    int checked = 0, failed = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            if (strncmp(e->d_name, kinds[k].prefix, strlen(kinds[k].prefix)))
                continue;
            char path[4096];
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            FILE *f = fopen(path, "rb");
            static uint8_t buf[1 << 20];
            size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
            if (f)
                fclose(f);
            ssh_served_t got = logged_in ? ssh_server_replay_logged_in(buf, n)
                                         : ssh_server_replay(buf, n);
            checked++;
            if (got != kinds[k].want) {
                fprintf(stderr, "%s: replays to %d, recorded as %d\n", e->d_name, got,
                        kinds[k].want);
                failed++;
            }
        }
    }
    closedir(d);
    printf("%d seeds checked, %d failed\n", checked, failed);
    return failed || !checked;
}
