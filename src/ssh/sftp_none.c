// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SFTP on a board with no card (build-targets.md §3: FILES follows the carrier). wolfSSH is built
// without WOLFSSH_SFTP there (config/user_settings.h), so its SFTP server isn't in the image, but
// the copied pico-sshd server (src/ssh/pico-sshd/server.c, kept as upstream's) still calls these
// four. A client asking for the "sftp" subsystem gets its channel, and the session then ends at
// its first request, logged here: there is nothing to serve files from.

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfsftp.h>

#include "core/log.h"

int wolfSSH_SFTP_SetDefaultPath(WOLFSSH *ssh, const char *path) {
    (void)ssh;
    (void)path;
    return WS_SUCCESS;
}

int wolfSSH_SFTP_accept(WOLFSSH *ssh) {
    (void)ssh;
    return WS_FATAL_ERROR;
}

int wolfSSH_SFTP_PendingSend(WOLFSSH *ssh) {
    (void)ssh;
    return 0;
}

int wolfSSH_SFTP_read(WOLFSSH *ssh) {
    (void)ssh;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "sshd: sftp: no card on this board");
    return WS_FATAL_ERROR;
}
