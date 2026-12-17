// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a logged-in SSH client sends, to pico-sshd's real server.c and wolfSSH (#296; ssh_server.c):
// channel opens and requests, window adjusts, the "sftp" subsystem and its requests, a shell,
// a rekey's KEXINIT, closes. The input is a list of messages (ssh_server_replay_logged_in in
// ssh_replay.h), each sent as a packet in the clear: the server starts where a client has just
// logged in, before any keys, so no decryption stands between the fuzzer's bytes and the
// channel and SFTP code. The packet layer before login (and the transport's framing) is
// fuzz_ssh's. The card behind SFTP is memcard.c, whose oracle aborts on any change the card
// would make to a protected path, read as ext4 reads it and as FatFs would; sshd_harness.h's
// checks apply too (it found #311's hang and #326's busy retry in server.c's SFTP loop).

#include "ssh_replay.h"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ssh_server_init();
    ssh_server_replay_logged_in(data, size);
    return 0;
}
