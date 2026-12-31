// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// unz over gz.c, in the caller's own call. See unz.h.

#include "files/unz.h"

size_t unz_heap_sram(void) {
    return gz_heap_sram();
}

// What callers read, as gz.c has it now.
static void look(unz_t *u) {
    u->ended = u->gz.state == GZ_ENDED;
    u->trailing_zeros = u->gz.trailing_zeros;
    u->in_total = u->used = u->gz.in_total;
    u->out_total = u->gz.out_total;
    u->error = u->gz.error;
}

bool unz_init(unz_t *u) {
    bool ok = gz_init(&u->gz);
    look(u);
    return ok;
}

bool unz_init_raw(unz_t *u) {
    bool ok = gz_init_raw(&u->gz);
    look(u);
    return ok;
}

unz_result_t unz_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
                      size_t *out_len) {
    bool ok = gz_feed(&u->gz, in, in_len, out, out_cap, out_len);
    look(u);
    return ok ? UNZ_OK : UNZ_FAILED;
}

bool unz_pending(const unz_t *u) {
    return gz_pending(&u->gz);
}

bool unz_finish(unz_t *u) {
    bool ok = gz_finish(&u->gz);
    look(u);
    return ok;
}

bool unz_reset(unz_t *u) {
    bool ok = gz_reset(&u->gz);
    look(u);
    return ok;
}

void unz_end(unz_t *u) {
    gz_end(&u->gz);
}
