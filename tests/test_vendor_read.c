// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/vendor_read.c: the hold's side of `sd health`'s CMD56 read against a fake card:
// which states send nothing (and each its own result), the driver's answers as the command's
// results (a refusal that sent nothing against a card's rejection, which is probed afterwards),
// the check after a failure that the card still reads, no starting of the card again (the fake
// has no such call: that is for core 0, at the next mount), and the words for each outcome.
// sd_health.c's own messages are these (sdvendor_text()) and the frame's; the card job itself
// needs the firmware and isn't run on the host.

#include <stdio.h>
#include <string.h>

#include "files/vendor_read.h"
#include "sd_card_constants.h"
#include "test.h"

static struct {
    int err;                    // what the driver answers
    uint32_t r1;
    unsigned reads, probes;
    uint32_t last_arg;
    bool card_reads;            // the probe's answer
    unsigned marked;            // times the card was marked not initialized
    unsigned unsticks;          // reads that were given the last resort's record
    bool refuse_no_crc;         // the driver refuses the last resort: CRC checking is off
    uint8_t response;           // the data response it records when it sent the block
} m;

static int fake_read(void *ctx, uint32_t arg, uint8_t *buf, uint32_t *r1,
                     sdcard_unstick_t *u) {
    (void)ctx;
    m.reads++;
    if (u) {
        m.unsticks++;
        memset(u, 0, sizeof *u);
        if (m.refuse_no_crc) {
            u->refused_no_crc = true;
            *r1 = 0xFF;
            return SD_BLOCK_DEVICE_ERROR_REFUSED;
        }
        if (m.err == SD_BLOCK_DEVICE_ERROR_NO_RESPONSE) {
            u->sent = true;
            u->response = m.response;
            u->r2_valid = true;
            u->r2 = 0;
            u->cmd0_tried = true;
            u->cmd0_r1 = 0x01;
        }
    }
    m.last_arg = arg;
    *r1 = m.r1;
    if (m.err == SD_BLOCK_DEVICE_ERROR_NONE)
        memset(buf, 0x5A, 512);
    return m.err;
}

static bool fake_probe(void *ctx, uint8_t *buf) {
    (void)ctx;
    m.probes++;
    memset(buf, 0x11, 512);                     // sector 0, into the caller's own buffer
    return m.card_reads;
}

static void fake_mark(void *ctx) {
    (void)ctx;
    m.marked++;
}

static sdvendor_card_t held(void) {
    memset(&m, 0, sizeof m);
    m.r1 = 0x00;
    m.card_reads = true;
    return (sdvendor_card_t){.holding = true, .raw = true, .up = true, .read = fake_read,
                             .probe = fake_probe, .mark_not_init = fake_mark};
}

static sdcard_vendor_t go(const sdvendor_card_t *c, uint32_t arg, sdcard_vendor_info_t *info) {
    static uint8_t buf[512];
    memset(buf, 0, sizeof buf);
    return sdvendor_read(c, arg, buf, info);
}

#define CHECK_STR(actual, expected) do {                                                    \
        if (strcmp((actual), (expected)) != 0)                                              \
            fprintf(stderr, "got \"%s\"\n", (actual));                                     \
        CHECK(strcmp((actual), (expected)) == 0);                                           \
    } while (0)

TEST(a_good_read_is_ok_and_needs_no_probe) {
    sdvendor_card_t c = held();
    sdcard_vendor_info_t info;
    uint8_t buf[512] = {0};
    CHECK_EQ(sdvendor_read(&c, 0x110005FBu, buf, &info), SDCARD_VENDOR_OK);
    CHECK_EQ(buf[0], 0x5A);
    CHECK_EQ(buf[511], 0x5A);
    CHECK_EQ(m.last_arg, 0x110005FBu);
    CHECK_EQ(info.r1, 0x00);
    CHECK_EQ(info.err, 0);
    CHECK_EQ(m.reads, 1);
    CHECK_EQ(m.probes, 0);
}

TEST(each_state_that_cant_read_sends_nothing_and_says_which) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    c.holding = false;                          // no hold
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NOT_HELD);
    c = held();
    c.raw = false;                              // a Volume-mode hold
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NOT_HELD);
    c = held();
    c.up = false;                               // the card isn't initialized
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NOT_HELD);
    c = held();
    c.stopped = true;                           // `config reset` during the hold
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STOPPED);
    c = held();
    c.stuck = true;                             // an erase never finished
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STUCK);
    // A stuck card is marked not up, and is still said to be stuck; stuck outranks stopped.
    c = held();
    c.stuck = true;
    c.up = false;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STUCK);
    c.stopped = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STUCK);
    CHECK_EQ(m.reads, 0);                       // nothing sent, nothing asked of the card
    CHECK_EQ(m.probes, 0);
    CHECK_EQ(info.r1, 0xFF);
    // Not even a hold at all with a stuck erase: not held comes first.
    c = held();
    c.holding = false;
    c.stuck = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NOT_HELD);
}

TEST(a_refusal_sends_nothing_and_isnt_probed) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    CHECK_EQ(go(&c, 0x00000000u, &info), SDCARD_VENDOR_REFUSED);    // bit 0 clear: a write
    CHECK_EQ(go(&c, 0x110005FAu, &info), SDCARD_VENDOR_REFUSED);
    CHECK_EQ(go(&c, 0xFFFFFFFEu, &info), SDCARD_VENDOR_REFUSED);
    CHECK_EQ(m.reads, 0);
    c.read = NULL;                              // a bus with no such read
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REFUSED);
    CHECK_EQ(m.probes, 0);
    // The driver refusing (it sent nothing) is a refusal, and the card is not probed for it.
    c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_REFUSED;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REFUSED);
    CHECK_EQ(m.reads, 1);
    CHECK_EQ(m.probes, 0);
    CHECK(!info.usable);
}

TEST(a_rejection_after_something_was_sent_is_not_a_refusal) {
    // The driver's PARAMETER (a failed stop of a write, an R1 address error) was sent: probed.
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_PARAMETER;
    m.r1 = 0xFF;                                // as when the stop failed: no R1 of the CMD56's
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REJECTED);
    CHECK_EQ(m.probes, 1);
    CHECK(info.usable);
    c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_PARAMETER;
    m.r1 = 0x20;                                // an address error
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REJECTED);
    CHECK_EQ(info.r1, 0x20);
    CHECK_EQ(m.probes, 1);
    c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_WRITE;        // anything else
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REJECTED);
    CHECK_EQ(m.probes, 1);
}

TEST(the_drivers_answers_map_to_the_results) {
    static const struct { int err; uint32_t r1; sdcard_vendor_t want; } cases[] = {
        {SD_BLOCK_DEVICE_ERROR_UNSUPPORTED, 0x05, SDCARD_VENDOR_ILLEGAL},
        {SD_BLOCK_DEVICE_ERROR_NO_RESPONSE, 0xFF, SDCARD_VENDOR_NO_ANSWER},
        {SD_BLOCK_DEVICE_ERROR_NO_RESPONSE, 0x00, SDCARD_VENDOR_NO_ANSWER},
        {SD_BLOCK_DEVICE_ERROR_CRC, 0x00, SDCARD_VENDOR_CRC},
        {SD_BLOCK_DEVICE_ERROR_CRC, 0x08, SDCARD_VENDOR_CRC},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        sdcard_vendor_info_t info;
        sdvendor_card_t c = held();
        m.err = cases[i].err;
        m.r1 = cases[i].r1;
        CHECK_EQ(go(&c, 1, &info), cases[i].want);
        CHECK_EQ(info.r1, cases[i].r1);
        CHECK_EQ(info.err, cases[i].err);
        CHECK_EQ(m.probes, 1);                  // every one that was sent is checked after
    }
}

TEST(after_a_failure_the_card_is_probed_once_and_not_started_again) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
    m.r1 = 0x05;
    m.card_reads = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_ILLEGAL);
    CHECK(info.usable);
    CHECK_EQ(m.probes, 1);
    CHECK_EQ(m.reads, 1);
    CHECK_EQ(m.marked, 0);                      // a card that still reads is left up
    // A card that no longer reads: said, once probed; nothing else is tried here (the type has
    // no initialization to call: it is left to the hold's end, which marks the card to start
    // afresh at the next mount, on core 0).
    c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    m.r1 = 0xFF;
    m.card_reads = false;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NO_ANSWER);
    CHECK(!info.usable);
    CHECK_EQ(m.probes, 1);
    CHECK_EQ(m.reads, 1);
    CHECK_EQ(m.marked, 1);                      // marked not initialized: the next mount starts it
    // No probe given: not usable.
    c = held();
    c.probe = NULL;
    m.err = SD_BLOCK_DEVICE_ERROR_CRC;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_CRC);
    CHECK(!info.usable);
    CHECK_EQ(m.marked, 1);
    // No mark callback: the same, without one.
    c = held();
    c.mark_not_init = NULL;
    m.err = SD_BLOCK_DEVICE_ERROR_CRC;
    m.card_reads = false;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_CRC);
    CHECK_EQ(m.marked, 0);
}

// Nothing sent, nothing marked: a refusal, a stop, a stuck card, and a card that answered.
TEST(only_a_failed_probe_marks_the_card) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    m.card_reads = false;
    CHECK_EQ(go(&c, 0, &info), SDCARD_VENDOR_REFUSED);
    m.err = SD_BLOCK_DEVICE_ERROR_REFUSED;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REFUSED);
    c.stopped = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STOPPED);
    c.stopped = false;
    c.stuck = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_STUCK);
    c.stuck = false;
    m.err = SD_BLOCK_DEVICE_ERROR_NONE;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_OK);
    CHECK_EQ(m.marked, 0);
    CHECK_EQ(m.probes, 0);
    m.err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NO_ANSWER);
    CHECK_EQ(m.marked, 1);
}

TEST(the_words_say_each_outcome_plainly) {
    char s[160], v[160];
    sdcard_vendor_info_t info = {.r1 = 0x05, .err = 2, .usable = true};
    sdvendor_text(SDCARD_VENDOR_ILLEGAL, &info, 1, s, sizeof s, v, sizeof v);
    CHECK_STR(s, "the card doesn't answer CMD56 reads: it answered illegal command (R1 0x05)");
    CHECK_STR(v, "the card still reads");
    info.r1 = 0xFF;
    info.usable = false;
    sdvendor_text(SDCARD_VENDOR_NO_ANSWER, &info, 1, s, sizeof s, v, sizeof v);
    CHECK_STR(s, "the card doesn't answer CMD56 reads: it gave no answer");
    CHECK(strstr(v, "no longer reads"));
    CHECK(strstr(v, "next 'sd mount'"));
    CHECK(strstr(v, "take it out and put it in"));
    info.r1 = 0x00;
    sdvendor_text(SDCARD_VENDOR_NO_ANSWER, &info, 1, s, sizeof s, v, sizeof v);
    CHECK(strstr(s, "answered (R1 0x00) but sent no data"));
    sdvendor_text(SDCARD_VENDOR_CRC, &info, 1, s, sizeof s, v, sizeof v);
    CHECK(strstr(s, "failed its CRC"));
    sdvendor_text(SDCARD_VENDOR_REJECTED, &info, 1, s, sizeof s, v, sizeof v);
    CHECK(strstr(s, "answered with an error"));
}

TEST(the_cases_that_sent_nothing_each_have_their_own_words_and_no_verdict) {
    static const sdcard_vendor_t nothing[] = {SDCARD_VENDOR_REFUSED, SDCARD_VENDOR_NOT_HELD,
                                              SDCARD_VENDOR_STOPPED, SDCARD_VENDOR_STUCK};
    char all[5][160], v[160];
    sdcard_vendor_info_t info = {.r1 = 0xFF};
    for (unsigned i = 0; i < 4; i++) {
        sdvendor_text(nothing[i], &info, 1, all[i], sizeof all[i], v, sizeof v);
        CHECK(strstr(all[i], "not sent"));
        CHECK_STR(v, "");
        CHECK(strstr(all[i], "doesn't answer") == NULL);
        for (unsigned j = 0; j < i; j++)
            CHECK(strcmp(all[i], all[j]) != 0);
    }
    CHECK(strstr(all[2], "config reset"));
    CHECK(strstr(all[3], "power the board off"));
    CHECK(strstr(all[1], "isn't up"));
    // A refusal says whether bit 0 was the reason.
    sdvendor_text(SDCARD_VENDOR_REFUSED, &info, 0x110005FAu, all[4], sizeof all[4], v, sizeof v);
    CHECK(strstr(all[4], "bit 0 clear"));
    CHECK(strstr(all[0], "bus can't read CMD56"));
    // Cut, never overrun, in a small buffer.
    char small[16];
    sdvendor_text(SDCARD_VENDOR_STUCK, &info, 1, small, sizeof small, v, sizeof v);
    CHECK_EQ(strlen(small), 15);
}

TEST(the_last_resort_is_asked_for_only_when_the_card_says_so) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    m.err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    m.r1 = 0x00;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NO_ANSWER);
    CHECK_EQ(m.unsticks, 0);                    // the default: never
    CHECK(!info.unstick_asked);
    CHECK(!info.unstick.sent);
    c = held();
    c.unstick = true;
    m.err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    m.r1 = 0x00;
    m.response = 0x0B;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_NO_ANSWER);
    CHECK_EQ(m.unsticks, 1);
    CHECK(info.unstick_asked);
    CHECK(info.unstick.sent);
    CHECK_EQ(info.unstick.response, 0x0B);
    // A good read with it asked for sends nothing more, and says nothing.
    c = held();
    c.unstick = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_OK);
    CHECK(!info.unstick.sent);
    char line[128];
    CHECK(!sdvendor_unstick_line(&info, 0, line, sizeof line));
}

TEST(a_card_with_crc_checking_off_refuses_the_last_resort_and_says_why) {
    sdcard_vendor_info_t info;
    sdvendor_card_t c = held();
    c.unstick = true;
    m.refuse_no_crc = true;
    CHECK_EQ(go(&c, 1, &info), SDCARD_VENDOR_REFUSED);
    CHECK(info.unstick.refused_no_crc);
    CHECK_EQ(m.probes, 0);                      // nothing was sent: nothing to check
    char summary[160], verdict[160];
    sdvendor_text(SDCARD_VENDOR_REFUSED, &info, 1, summary, sizeof summary, verdict,
                  sizeof verdict);
    CHECK(strstr(summary, "--unstick"));
    CHECK(strstr(summary, "CRC checking"));
    CHECK(!sdvendor_unstick_line(&info, 0, summary, sizeof summary));
}

TEST(the_last_resorts_lines_give_the_response_r2_and_cmd0) {
    sdcard_vendor_info_t info;
    memset(&info, 0, sizeof info);
    char line[128];
    CHECK(!sdvendor_unstick_line(&info, 0, line, sizeof line));     // not asked
    info.unstick_asked = true;
    CHECK(!sdvendor_unstick_line(&info, 0, line, sizeof line));     // not sent
    info.unstick = (sdcard_unstick_t){.sent = true, .response = 0x0B, .r2_valid = true,
                                         .r2 = 0x0000, .cmd0_tried = true, .cmd0_r1 = 0x01};
    char all[4][128];
    for (unsigned n = 0; n < 4; n++)
        CHECK(sdvendor_unstick_line(&info, n, all[n], sizeof all[n]));
    CHECK(!sdvendor_unstick_line(&info, 4, line, sizeof line));
    CHECK(strstr(all[0], "wrong CRC16"));
    CHECK(strstr(all[1], "0x0b"));
    CHECK(strstr(all[1], "rejected, CRC error"));
    CHECK(strstr(all[2], "R2 0x0000"));
    CHECK(strstr(all[3], "answered idle"));
    // The bad outcomes say so: accepted, write error, nothing, busy, no R2, CMD0 not idle.
    info.unstick.response = 0x05;
    info.unstick.busy_timeout = true;
    CHECK(sdvendor_unstick_line(&info, 1, line, sizeof line));
    CHECK(strstr(line, "0x05"));
    CHECK(strstr(line, "ACCEPTED"));
    CHECK(strstr(line, "still busy"));
    info.unstick.response = 0x0D;
    CHECK(sdvendor_unstick_line(&info, 1, line, sizeof line));
    CHECK(strstr(line, "write error"));
    info.unstick.response = 0xFF;
    CHECK(sdvendor_unstick_line(&info, 1, line, sizeof line));
    CHECK(strstr(line, "no data response"));
    info.unstick.r2_valid = false;
    CHECK(sdvendor_unstick_line(&info, 2, line, sizeof line));
    CHECK(strstr(line, "no usable answer"));
    info.unstick.cmd0_r1 = 0x00;
    CHECK(sdvendor_unstick_line(&info, 3, line, sizeof line));
    CHECK(strstr(line, "not idle"));
    info.unstick.cmd0_r1 = 0xFF;
    CHECK(sdvendor_unstick_line(&info, 3, line, sizeof line));
    CHECK(strstr(line, "no answer"));
    // Cut, never overrun.
    char small[12];
    CHECK(sdvendor_unstick_line(&info, 3, small, sizeof small));
    CHECK_EQ(strlen(small), 11);
}

TEST_MAIN(
    RUN(a_good_read_is_ok_and_needs_no_probe);
    RUN(each_state_that_cant_read_sends_nothing_and_says_which);
    RUN(a_refusal_sends_nothing_and_isnt_probed);
    RUN(a_rejection_after_something_was_sent_is_not_a_refusal);
    RUN(the_drivers_answers_map_to_the_results);
    RUN(after_a_failure_the_card_is_probed_once_and_not_started_again);
    RUN(only_a_failed_probe_marks_the_card);
    RUN(the_words_say_each_outcome_plainly);
    RUN(the_cases_that_sent_nothing_each_have_their_own_words_and_no_verdict);
    RUN(the_last_resort_is_asked_for_only_when_the_card_says_so);
    RUN(a_card_with_crc_checking_off_refuses_the_last_resort_and_says_why);
    RUN(the_last_resorts_lines_give_the_response_r2_and_cmd0);
)
