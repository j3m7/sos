// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A line of a card job's log ring (card_job.c), from core 1 to core 0: the priority as two hex
// digits, then the text. Read without sscanf(), which nothing else in the firmware uses: it is
// about 7 KB of flash (#123). Host tested (tests/test_card_logline.c).

#ifndef SOS_CARD_LOGLINE_H
#define SOS_CARD_LOGLINE_H

static inline int card_logline_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The line's priority, 0 to 255, its text being at line + 2; -1 if it doesn't start with two hex
// digits (a space, a sign or "0x" isn't one).
static inline int card_logline_priority(const char *line) {
    int hi = card_logline_digit(line[0]);
    int lo = hi < 0 ? -1 : card_logline_digit(line[1]);
    return lo < 0 ? -1 : hi << 4 | lo;
}

#endif
