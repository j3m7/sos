// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wifi_events.h: which of the chip's events the driver gets.

#include "test.h"

#include "net/wifi_events.h"

TEST(every_event_of_both) {
    unsigned station = 0, access_point = 0;
    for (unsigned type = 0; type < 256; type++) {
        station += wifi_event_for_driver(false, type);
        access_point += wifi_event_for_driver(true, type);
    }
    CHECK_EQ(station, 256);
    CHECK_EQ(access_point, 1);
    CHECK(wifi_event_for_driver(true, 16));         // the link
}

TEST_MAIN(RUN(every_event_of_both);)
