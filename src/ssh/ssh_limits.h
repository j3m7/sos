// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How many SSH sessions there are at once, and of which kind. Everything sized by them uses these:
// the server's slots (ssh/sshd.c), the tables of shells (shell/shell.h, chat/chat.h, net/ping.c)
// and lwIP's heap and pools (config/lwipopts.h). Macros only, as lwIP's options include it.
//
// A Pico Plus 2 W has SFTP's large buffers in PSRAM (psram.md §3.3), and room for six: 4 places
// for shells and 2 for SFTP. A Pico 2 W has 3 places for either kind. Who may take the last ones:
// ssh/ssh_login.h.

#ifndef SOS_SSH_LIMITS_H
#define SOS_SSH_LIMITS_H

#ifndef SOS_SSH_MAX_SESSIONS
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define SOS_SSH_MAX_SHELLS 4
#define SOS_SSH_MAX_SFTP 2
#define SOS_SSH_MAX_SESSIONS (SOS_SSH_MAX_SHELLS + SOS_SSH_MAX_SFTP)
#else
#define SOS_SSH_MAX_SESSIONS 3
#endif
#endif
// No places of their own: either kind takes any.
#ifndef SOS_SSH_MAX_SHELLS
#define SOS_SSH_MAX_SHELLS SOS_SSH_MAX_SESSIONS
#endif
#ifndef SOS_SSH_MAX_SFTP
#define SOS_SSH_MAX_SFTP SOS_SSH_MAX_SESSIONS
#endif

#endif
