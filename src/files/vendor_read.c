// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The hold's CMD56 read (vendor_read.h).

#include "files/vendor_read.h"

#include <stdio.h>
#include <string.h>

#include "sd_card_constants.h"

sdcard_vendor_t sdvendor_read(const sdvendor_card_t *card, uint32_t arg, uint8_t *buf,
                              sdcard_vendor_info_t *info) {
    *info = (sdcard_vendor_info_t){.r1 = 0xFF};
    if (!card->holding || !card->raw)
        return SDCARD_VENDOR_NOT_HELD;
    if (card->stuck)                            // before `up`: a stuck card is marked not up
        return SDCARD_VENDOR_STUCK;
    if (card->stopped)
        return SDCARD_VENDOR_STOPPED;
    if (!card->up)
        return SDCARD_VENDOR_NOT_HELD;
    // The driver refuses it too (bit 0 is CMD56's direction: 1 reads, 0 writes); here first.
    if (!(arg & 1u) || !card->read)
        return SDCARD_VENDOR_REFUSED;
    int r = card->read(card->ctx, arg, buf, &info->r1);
    info->err = r;
    if (r == SD_BLOCK_DEVICE_ERROR_NONE)
        return SDCARD_VENDOR_OK;
    sdcard_vendor_t how;
    switch ((block_dev_err_t)r) {
    case SD_BLOCK_DEVICE_ERROR_REFUSED:
        return SDCARD_VENDOR_REFUSED;           // the driver sent nothing: nothing to recover
    case SD_BLOCK_DEVICE_ERROR_UNSUPPORTED:
        how = SDCARD_VENDOR_ILLEGAL;
        break;
    case SD_BLOCK_DEVICE_ERROR_NO_RESPONSE:
        how = SDCARD_VENDOR_NO_ANSWER;
        break;
    case SD_BLOCK_DEVICE_ERROR_CRC:
        how = SDCARD_VENDOR_CRC;
        break;
    default:                                    // PARAMETER included: the card's, once sent
        how = SDCARD_VENDOR_REJECTED;
        break;
    }
    // Something was sent to a card that may not know it: does it still read?
    info->usable = card->probe && card->probe(card->ctx);
    if (!info->usable && card->mark_not_init)
        card->mark_not_init(card->ctx);
    return how;
}

void sdvendor_text(sdcard_vendor_t r, const sdcard_vendor_info_t *info, uint32_t arg,
                   char *summary, size_t summary_len, char *verdict, size_t verdict_len) {
    char why[96];
    if (verdict_len)
        verdict[0] = '\0';
    switch (r) {
    case SDCARD_VENDOR_OK:
        snprintf(summary, summary_len, "read 512 bytes");
        return;
    case SDCARD_VENDOR_REFUSED:
        if (!(arg & 1u))
            snprintf(summary, summary_len, "not sent: argument 0x%08lx has bit 0 clear (a CMD56 "
                     "write)", (unsigned long)arg);
        else
            snprintf(summary, summary_len, "not sent: this bus can't read CMD56 with argument "
                     "0x%08lx", (unsigned long)arg);
        return;
    case SDCARD_VENDOR_NOT_HELD:
        snprintf(summary, summary_len, "not sent: the card isn't up");
        return;
    case SDCARD_VENDOR_STOPPED:
        snprintf(summary, summary_len, "not sent: stopped, the board's configuration was erased "
                 "('config reset') during it");
        return;
    case SDCARD_VENDOR_STUCK:
        snprintf(summary, summary_len, "not sent: the card is still busy with an erase: "
                 "power-cycle it (take it out and put it in)");
        return;
    case SDCARD_VENDOR_ILLEGAL:
        snprintf(why, sizeof(why), "answered illegal command (R1 0x%02x)", (unsigned)info->r1);
        break;
    case SDCARD_VENDOR_NO_ANSWER:
        if (info->r1 == 0xFF)
            snprintf(why, sizeof(why), "gave no answer");
        else
            snprintf(why, sizeof(why), "answered (R1 0x%02x) but sent no data", (unsigned)info->r1);
        break;
    case SDCARD_VENDOR_CRC:
        snprintf(why, sizeof(why), "sent data that failed its CRC (R1 0x%02x)", (unsigned)info->r1);
        break;
    case SDCARD_VENDOR_REJECTED:
    default:
        snprintf(why, sizeof(why), "answered with an error (R1 0x%02x, driver code %d)",
                 (unsigned)info->r1, info->err);
        break;
    }
    snprintf(summary, summary_len, "the card doesn't answer CMD56 reads: it %s", why);
    snprintf(verdict, verdict_len, "%s", info->usable
             ? "the card still reads"
             : "the card no longer reads: it is started again at the next 'sd mount'; if that "
               "fails, take it out and put it in");
}
