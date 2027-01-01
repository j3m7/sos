// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// WPA3 clients of the board's own network that came with a key from before and were refused. The chip lets
// one log in then, and forgets it without a word at its next clean-up, which comes every 60 s: its link is
// gone for some 11 s. Sent away once more after the login, its next one lasts (docs/design/access-point.md
// §3.3). This says which client that is, and when.
//
// Pure C, host tested (tests/test_ap_refused.c). Times are in ms and may wrap.

#ifndef SOS_AP_REFUSED_H
#define SOS_AP_REFUSED_H

#include <stdbool.h>
#include <stdint.h>

#define AP_REFUSED_KEY      53u             // the reason in the chip's event: it doesn't know the key
#define AP_REFUSED_N        10u             // as many as the chip lets in; one more takes the oldest's place,
                                            // but never that of one that waits for its minute (DONE)
#define AP_REFUSED_MS       30000u          // a login later than this after the last step is another matter
// From the login until it is sent away. An SOS client's first login after the refusal is one without keys,
// and it associates again within 2 s: that one must not count.
#define AP_REFUSED_LOGIN_MS 3000u
#define AP_REFUSED_ONCE_MS  60000u          // not again within this after it, whoever else comes: no client goes round in circles

typedef struct {
    uint8_t mac[6], step;
    uint32_t at;                            // of the last step
} ap_refused_client_t;

typedef struct {
    ap_refused_client_t c[AP_REFUSED_N];
} ap_refused_t;                             // all 0: nobody

// A client has associated, with the reason the chip gives: 0, or why it was refused.
void ap_refused_assoc(ap_refused_t *r, const uint8_t mac[6], uint32_t reason, uint32_t now);
// One has associated again and is sent away for that (wifi_ap_came_back()): its login didn't count.
void ap_refused_again(ap_refused_t *r, const uint8_t mac[6], uint32_t now);
// The next one to send away now. False: none.
bool ap_refused_due(ap_refused_t *r, uint8_t mac[6], uint32_t now);

#endif
