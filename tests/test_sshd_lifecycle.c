// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's server taken down while a refused ("server busy") connection is still delivering
// its message, as sshd_stop() does on `config reset` (#485, audit F094/F111): the real server.c
// over the fake lwIP (tests/fuzz/sshd_harness.c). Before the fix the refused pcb kept the freed
// server as its callbacks' arg, and the client's FIN, a reset or the 2 s poll then read and
// decremented freed heap (ASan: heap-use-after-free in busy_release / busy_err).

#include <stdio.h>
#include <stdlib.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "test.h"

#define IP4(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

enum { BY_FIN, BY_RST, BY_POLL };

// Three clients take the three slots, a fourth is refused and kept open for its message; then
// the server goes, then the refused client does `how`.
static void stop_with_refused_pending(int how) {
    sh_begin(SH_FRESH);
    fake_conn_t *c[4];
    for (unsigned i = 0; i < 4; i++) {
        c[i] = fake_connect(IP4(10, 0, 0, 1 + i), (uint16_t)(40000 + i));
        CHECK(c[i] != NULL);
        sh_pass();
    }
    // The refused one got its reply and is waiting for the client to hang up.
    size_t len = 0;
    const uint8_t *out = fake_conn_output(c[3], &len);
    CHECK(fake_conn_open(c[3]));
    CHECK(len > 0 && out && !memcmp(out, "SSH-2.0-", 8));

    sh_destroy();
    CHECK(!fake_conn_open(c[3]));               // aborted with the server, not left behind

    if (how == BY_FIN)
        fake_fin(c[3]);
    else if (how == BY_RST)
        fake_reset(c[3]);
    else {
        fake_poll_now(c[3]);
        fake_time(3 * 1000 * 1000);
    }
    fake_irq();                                 // where the callbacks ran on freed memory
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

TEST(stop_then_fin) {
    stop_with_refused_pending(BY_FIN);
}

TEST(stop_then_reset) {
    stop_with_refused_pending(BY_RST);
}

TEST(stop_then_poll) {
    stop_with_refused_pending(BY_POLL);
}

int main(void) {
    RUN(stop_then_fin);
    RUN(stop_then_reset);
    RUN(stop_then_poll);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
