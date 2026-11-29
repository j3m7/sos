// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSH's server as the board runs it (tests/fuzz/ssh_server.h): the input is everything a
// client sends on the connection, from its version line on. The first code anyone who can
// reach port 22 gets to: the version exchange, KEXINIT and algorithm negotiation, the key
// exchange (mlkem768x25519, curve25519, ECDH P-256), NEWKEYS. After that the stream is
// encrypted, so mutations there fail the MAC; the seeds are recorded sessions of OpenSSH's
// ssh and sftp (tests/fuzz/ssh_record.c), which replay byte for byte past login (the server's
// RNG is fixed), so they keep login, the shell channel and SFTP in the corpus. Mutating SFTP
// itself is fuzz_sftp's job. The card is memcard.c, with its protected-path oracle.
//
// ASan and UBSan are the checks, and that no loop spins (ssh_server.c MAX_ROUNDS).

#include "ssh_replay.h"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ssh_server_init();
    ssh_server_replay(data, size);
    return 0;
}
