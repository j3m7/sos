// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updtrial.h"

#include <string.h>

#include "test.h"

static updtrial_state_t healthy(uint64_t ms) {
    return (updtrial_state_t){.up_ms = ms, .health_ok = true, .config_ok = true,
                              .network_ok = true,
                              .wifi_wanted = true, .wifi_joined = true,
                              .ssh_wanted = true, .ssh_listening = true};
}

TEST(a_healthy_image) {
    updtrial_state_t s = healthy(0);
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_WAIT);
    s.up_ms = UPDTRIAL_KEEP_MS - 1;
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_WAIT);
    s.up_ms++;
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_KEEP);
    s.up_ms = UPDTRIAL_DEADLINE_MS + 5;         // a main loop that came late
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_KEEP);
}

// Every combination: kept only with all that is wanted, else given up at the deadline, not before.
TEST(every_state) {
    for (unsigned b = 0; b < 128; b++) {
        updtrial_state_t s = {.health_ok = b & 1, .config_ok = b & 2, .wifi_wanted = b & 4,
                              .wifi_joined = b & 8, .ssh_wanted = b & 16, .ssh_listening = b & 32,
                              .network_ok = b & 64};
        bool good = (b & 1) && (b & 2) && (b & 64) &&
                    (!(b & 4) || ((b & 8) && (!(b & 16) || (b & 32))));
        CHECK_EQ(updtrial_waits_for(&s) == NULL, good);
        s.up_ms = UPDTRIAL_DEADLINE_MS - 1;
        CHECK_EQ(updtrial_judge(&s), good ? UPDTRIAL_KEEP : UPDTRIAL_WAIT);
        s.up_ms++;
        CHECK_EQ(updtrial_judge(&s), good ? UPDTRIAL_KEEP : UPDTRIAL_GIVE_UP);
    }
}

TEST(two_networks) {
    for (unsigned b = 0; b < 64; b++) {
        bool both = b & 1, had = b & 2, saved = b & 4, own = b & 8, joined = b & 16, any = joined || b & 32;
        updtrial_state_t s = healthy(UPDTRIAL_KEEP_MS);
        updtrial_wifi(&s, both, had, saved, own, joined, any);
        bool keep = !(had || saved || own) ? true : both && had ? joined : any;
        CHECK_EQ(updtrial_judge(&s), keep ? UPDTRIAL_KEEP : UPDTRIAL_WAIT);
    }
    updtrial_state_t s = healthy(UPDTRIAL_DEADLINE_MS);
    updtrial_wifi(&s, true, true, true, true, false, true);     // it was joined, and has only its own now
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_GIVE_UP);
    updtrial_wifi(&s, true, false, true, true, false, true);    // in the field
    CHECK_EQ(updtrial_judge(&s), UPDTRIAL_KEEP);
}

TEST(the_record) {
    updtrial_record_t r = {.outcome = UPDTRIAL_GIVEN_UP, .slot = 1}, back;
    uint8_t b[UPDTRIAL_RECORD_LEN], blank[UPDTRIAL_RECORD_LEN];
    memset(r.version, 'v', sizeof(r.version) - 1);      // the longest
    strcpy(r.reason, "Wi-Fi");
    updtrial_encode(&r, b);
    CHECK(updtrial_decode(b, &back));
    CHECK_EQ(back.outcome, UPDTRIAL_GIVEN_UP);
    CHECK_EQ(back.slot, 1);
    CHECK(!back.reported);
    CHECK(!strcmp(back.version, r.version));
    CHECK(!strcmp(back.reason, r.reason));
    for (unsigned i = 0; i < 8 * sizeof(b); i++) {      // any bit wrong
        b[i / 8] ^= (uint8_t)(1u << i % 8);
        CHECK(!updtrial_decode(b, &back));
        CHECK_EQ(back.outcome, UPDTRIAL_NONE);
        b[i / 8] ^= (uint8_t)(1u << i % 8);
    }
    for (unsigned n = 0; n < sizeof(b) - 1; n++) {      // written only so far
        memset(blank, 0xff, sizeof(blank));
        memcpy(blank, b, n);
        CHECK(!updtrial_decode(blank, &back));
    }
    memset(blank, 0, sizeof(blank));
    CHECK(!updtrial_decode(blank, &back));
}

TEST(who_reports) {
    for (unsigned o = UPDTRIAL_NONE; o <= UPDTRIAL_GIVEN_UP; o++)
        for (uint8_t running = 0; running < 2; running++) {
            updtrial_record_t r = {.outcome = (updtrial_outcome_t)o, .slot = 1};
            bool undone = o == UPDTRIAL_STARTED || o == UPDTRIAL_GIVEN_UP;
            CHECK_EQ(updtrial_undone(&r, running), undone && running == 0);
            r.reported = true;
            CHECK(!updtrial_undone(&r, running));
        }
}

TEST_MAIN(RUN(a_healthy_image); RUN(every_state); RUN(two_networks); RUN(the_record); RUN(who_reports);)
