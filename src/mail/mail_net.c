// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "mail/mail_net.h"

#include "core/loopwake.h"

// A write that was refused is tried again this soon: an ACK wakes the loop, but nothing does when
// lwIP was out of memory with none of our bytes on their way.
#define REFUSED_WAIT_US 100000u

static struct {
    bool moved;                         // bytes read or written in this step
    bool empty;                         // its last read found nothing
    bool refused;                       // its last write found no room
} step;

static int io_read(void *ctx, uint8_t *buf, size_t cap) {
    int r = tls_read(ctx, buf, cap);
    step.empty = r == 0;
    step.moved |= r > 0;
    return r;
}

static int io_write(void *ctx, const uint8_t *buf, size_t n) {
    int w = tls_write(ctx, buf, n);
    step.refused = w == 0;
    step.moved |= w > 0;
    return w;
}

mail_io_t mail_net_io(tls_conn_t *c) {
    return (mail_io_t){io_read, io_write, c};
}

void mail_net_step(void) {
    step.moved = step.empty = step.refused = false;
}

void mail_net_next(shell_t *sh, bool awaited) {
    if (!awaited || step.moved || !step.empty)
        shell_job_ready(sh);
    else
        shell_job_wait_event(sh, WAKE_NET, shell_now_us() + (step.refused ? REFUSED_WAIT_US
                                                                         : SHELL_WAIT_MAX_US));
}

void mail_net_wait(shell_t *sh) {
    if (step.moved)
        shell_job_ready(sh);
    else
        shell_job_wait_event(sh, WAKE_NET, shell_now_us() + SHELL_WAIT_MAX_US);
}

void mail_net_moved(void) {
    step.moved = true;
}
