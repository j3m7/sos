// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For programs built as for the Plus 2 W that have no core 1: unz_init_apart() decodes in the call, as on the Pico 2 W.
// The service itself is test_unz_apart.c's.

#include <stdlib.h>

#include "files/unz_apart.h"

#ifdef CORE1_USER
bool unz_init_apart(unz_t *u, const struct shell *sh, const char *cmd) { (void)sh, (void)cmd; return unz_init(u); }
size_t unz_heap_apart(void) { return unz_heap_sram(); }
unz_result_t unz_apart_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap, size_t *out_len) {
    (void)u, (void)in, (void)in_len, (void)out, (void)out_cap, (void)out_len;
    abort();
}
bool unz_apart_pending(const unz_t *u) { (void)u; abort(); }
bool unz_apart_finish(unz_t *u) { (void)u; abort(); }
bool unz_apart_reset(unz_t *u) { (void)u; abort(); }
void unz_apart_end(unz_t *u) { (void)u; abort(); }
#endif
