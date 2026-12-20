// Host stand-in for wolfSSH's wolfsftp.h: the one call src/ssh/sshd.c makes from sftp_step_cb()
// (the SFTP start directory). For tests/fuzz/fuzz_sshd_auth.c only; it records nothing.
#pragma once

#include <wolfssh/ssh.h>

static inline int wolfSSH_SFTP_SetDefaultPath(WOLFSSH *ssh, const char *path) {
    (void)ssh;
    (void)path;
    return 0;
}
