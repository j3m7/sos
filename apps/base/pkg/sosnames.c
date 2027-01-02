// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/sosnames.h"

#include <string.h>

// `watch` and `ssh` are to become programs of packages too: the change that moves one takes its name off this list.
bool pkg_name_sos_only(const char *name) {
    static const char *const names[] = {
        // They ask for a password, a passphrase or a key, or keep one.
        "login", "passwd", "rootsecret", "scp", "sd", "secret", "setup", "sftp", "sign", "signkey", "ssh", "ssh-keygen", "su", "sudo", "doas", "wg", "wifi",
        // They say who may do what, who gets in and by which way, and what is trusted or installed.
        "bootkey", "chgrp", "chmod", "chown", "config", "console", "fw", "group", "key", "native", "pin", "route", "secure", "shred", "tls", "update", "user", "verify",
        // They say what a name means and whose the shell is, or run other commands.
        "attach", "exit", "groups", "help", "id", "logout", "sh", "time", "watch", "which", "who", "whoami",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (!strcmp(name, names[i]))
            return true;
    return false;
}
