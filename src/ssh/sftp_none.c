// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SFTP on a board with no card (build-targets.md §3: FILES follows the carrier). wolfSSH is built
// without WOLFSSH_SFTP there (config/user_settings.h), so its SFTP server isn't in the image, but
// the copied pico-sshd server (src/ssh/pico-sshd/server.c, kept as upstream's) still calls these
// three. A client asking for the "sftp" subsystem gets its channel, and the session then ends at
// its first request, logged here: there is nothing to serve files from.

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h> // ssh->error: server.c's ssh_session_sftp() reads it after a read
#include <wolfssh/wolfsftp.h>

#include "core/log.h"

int wolfSSH_SFTP_SetDefaultPath(WOLFSSH *ssh, const char *path) {
    (void)ssh;
    (void)path;
    return WS_SUCCESS;
}

int wolfSSH_SFTP_PendingSend(WOLFSSH *ssh) {
    (void)ssh;
    return 0;
}

int wolfSSH_SFTP_read(WOLFSSH *ssh) {
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "sshd: sftp: no card on this board");
    // Not a WANT_WRITE, WINDOW_FULL or REKEYING left from an earlier pass: the caller would
    // take that as "try again" and wait or spin; a fatal error ends the session.
    ssh->error = WS_FATAL_ERROR;
    return WS_FATAL_ERROR;
}
