// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The hold's side of `sd health`'s CMD56 read, apart from the card and the card job's frame so
// that the host tests drive it against a fake card: which states refuse it, how the driver's
// answers map to what the command says, the check after a failure that the card still reads,
// and the words for each outcome. sdcard.c (sdcard_hold_vendor_read()) gives it the card's state
// and calls. Pure C, host-tested.

#ifndef SOS_FILES_VENDOR_READ_H
#define SOS_FILES_VENDOR_READ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SDCARD_VENDOR_OK,
    SDCARD_VENDOR_REFUSED,              // nothing sent: bit 0 clear, or the bus has no such read
    SDCARD_VENDOR_NOT_HELD,             // not in a Raw-mode hold, or the card isn't up
    SDCARD_VENDOR_STOPPED,              // the hold was stopped (`config reset` during it)
    SDCARD_VENDOR_STUCK,                // an earlier erase never finished: the card is left alone
    SDCARD_VENDOR_ILLEGAL,              // R1: illegal command
    SDCARD_VENDOR_NO_ANSWER,            // no R1 (r1 0xFF), or an R1 and then no data block
    SDCARD_VENDOR_CRC,                  // a CRC error, of the command or of the data
    SDCARD_VENDOR_REJECTED,             // any other error after something was sent
} sdcard_vendor_t;

typedef struct {
    uint32_t r1;                        // the card's R1 byte; 0xFF: none
    int err;                            // the driver's error code (0: none)
    bool usable;                        // after a failure that was sent: the card reads sector 0
} sdcard_vendor_info_t;

// The card as the read sees it: its state, and the two calls on it.
typedef struct {
    bool holding;                       // in a hold
    bool raw;                           // ... a Raw-mode one
    bool stopped;                       // sdcard_owner_gone() ran during it
    bool stuck;                         // an erase never finished (nothing may be sent)
    bool up;                            // the card is initialized
    // The driver's read_vendor(), NULL when the bus has none: returns a block_dev_err_t (as an
    // int) and gives R1.
    int (*read)(void *ctx, uint32_t arg, uint8_t *buf, uint32_t *r1);
    // One sector read through the library itself, not counted as the card's failure and not
    // marking it lost: does the card still answer?
    bool (*probe)(void *ctx);
    // The probe failed: mark the card not initialized (and its size unknown), so that the next
    // start of it, at a mount or a hold, sends CMD0 and the rest (the driver's init returns
    // early for a card it thinks is up). Flags only: no allocation, fine on core 1. May be NULL.
    void (*mark_not_init)(void *ctx);
    void *ctx;
} sdvendor_card_t;

// The read. Nothing is sent for a refused argument (bit 0 clear), a bus with no read, a hold
// that isn't a Raw one, a stopped hold, a stuck card or a card that isn't up. After a failure
// that was sent, `info->usable` says whether the card still reads; when it doesn't, the card is
// marked not initialized (mark_not_init), so the next mount starts it afresh. It is never started
// again here (that is not for core 1).
sdcard_vendor_t sdvendor_read(const sdvendor_card_t *card, uint32_t arg, uint8_t *buf,
                              sdcard_vendor_info_t *info);

// What to say of a result other than _OK: the job's summary and its verdict line ("" for none).
void sdvendor_text(sdcard_vendor_t r, const sdcard_vendor_info_t *info, uint32_t arg,
                   char *summary, size_t summary_len, char *verdict, size_t verdict_len);

#endif
