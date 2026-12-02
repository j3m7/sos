// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/tcpwnd.h (#678): a connection held below TCP_WND, and the window given
// back before tcp_close(), with lwIP's arithmetic done by hand on the fake pcb
// (tests/stubs/lwip_fake: TCP_WND 16 segments, SOS_TCP_WND_SMALL 8).

#include "net/tcpwnd.h"
#include "test.h"

TEST(pick_defaults_to_small_and_caps_at_tcp_wnd) {
    CHECK_EQ(tcpwnd_pick(0), (uint32_t)SOS_TCP_WND_SMALL);
    CHECK_EQ(tcpwnd_pick(TCP_WND), (uint32_t)TCP_WND);
    CHECK_EQ(tcpwnd_pick(TCP_WND + 1), (uint32_t)TCP_WND);
    CHECK_EQ(tcpwnd_pick(4 * TCP_MSS), (uint32_t)(4 * TCP_MSS));
}

// lwIP: tcp_receive() closes the window by what arrives, tcp_recved() reopens it by what the
// application took; tcp_close() resets unless rcv_wnd is TCP_WND.
static struct tcp_pcb fresh(void) {
    struct tcp_pcb pcb = {0};
    pcb.rcv_wnd = pcb.rcv_ann_wnd = TCP_WND;    // as tcp_alloc() and tcp_connect() leave it
    return pcb;
}

TEST(held_window_all_taken_closes_clean) {
    struct tcp_pcb pcb = fresh();
    tcpwnd_hold(&pcb, SOS_TCP_WND_SMALL);
    CHECK_EQ(pcb.rcv_wnd, SOS_TCP_WND_SMALL);
    CHECK_EQ(pcb.rcv_ann_wnd, SOS_TCP_WND_SMALL);
    pcb.rcv_wnd -= 3 * TCP_MSS;                 // three segments arrive
    pcb.rcv_wnd += 3 * TCP_MSS;                 // all taken
    tcpwnd_give_back(&pcb, SOS_TCP_WND_SMALL);
    CHECK_EQ(pcb.rcv_wnd, TCP_WND);             // tcp_close() sends a FIN
}

TEST(held_window_with_data_left_still_resets) {
    struct tcp_pcb pcb = fresh();
    tcpwnd_hold(&pcb, SOS_TCP_WND_SMALL);
    pcb.rcv_wnd -= 2 * TCP_MSS;                 // two segments arrive, nobody reads them
    tcpwnd_give_back(&pcb, SOS_TCP_WND_SMALL);
    CHECK(pcb.rcv_wnd != TCP_WND);              // tcp_close() resets, as without the hold
    CHECK_EQ(pcb.rcv_wnd, TCP_WND - 2 * TCP_MSS);
}

TEST(full_window_is_left_alone) {
    struct tcp_pcb pcb = fresh();
    tcpwnd_hold(&pcb, TCP_WND);                 // fetch's: nothing to hold
    CHECK_EQ(pcb.rcv_wnd, TCP_WND);
    pcb.rcv_wnd -= TCP_MSS;
    pcb.rcv_wnd += TCP_MSS;
    tcpwnd_give_back(&pcb, TCP_WND);
    CHECK_EQ(pcb.rcv_wnd, TCP_WND);
}

int main(void) {
    RUN(pick_defaults_to_small_and_caps_at_tcp_wnd);
    RUN(held_window_all_taken_closes_clean);
    RUN(held_window_with_data_left_still_resets);
    RUN(full_window_is_left_alone);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
