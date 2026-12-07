// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Phase 6's health checks (docs/design/health.md §9.9): `wifi` and `net-pools` are net/'s
// (net/net_check.c), `sd-bus` the card's (files/card_check.c). What's left here is the state
// dump's lines, printed in the order they always had.

#include "core/countcheck_board.h"

#if SOS_HAVE_FILES
#include "files/card_check.h"
#endif
#include "net/net_check.h"

#ifdef SOS_TEST_COMMANDS
void countcheck_board_dump(health_print_fn print, void *arg) {
    wifi_check_dump(print, arg);
#if SOS_HAVE_FILES
    sdbus_check_dump(print, arg);
#endif
    pools_check_dump(print, arg);
}
#endif
