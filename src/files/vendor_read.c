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
    *info = (sdcard_vendor_info_t){.r1 = 0xFF, .unstick_asked = card->unstick};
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
    int r = card->read(card->ctx, arg, buf, &info->r1, card->unstick ? &info->unstick : NULL);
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
    info->usable = card->probe && card->probe(card->ctx, buf);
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
        if (info->unstick.refused_no_crc)
            snprintf(summary, summary_len, "not sent: --unstick needs the card's CRC checking, "
                     "which is not on for this card (a block with a wrong CRC would be written)");
        else if (!(arg & 1u))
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

// The data response token is xxx0sss1: sss 010 accepted, 101 CRC error, 110 write error.
static const char *response_meaning(uint8_t b) {
    switch (b & 0x1F) {
    case 0x05: return "ACCEPTED: the card took the block as data";
    case 0x0B: return "rejected, CRC error (as hoped: nothing was written)";
    case 0x0D: return "rejected, write error";
    default:   return b == 0xFF ? "no data response" : "not a data response";
    }
}

bool sdvendor_unstick_line(const sdcard_vendor_info_t *info, unsigned n, char *out, size_t len) {
    const sdcard_unstick_t *u = &info->unstick;
    if (!info->unstick_asked || !u->sent || n > 3)
        return false;
    switch (n) {
    case 0:
        snprintf(out, len, "unstick: sent one 512-byte block of 0x00 with a wrong CRC16");
        break;
    case 1:
        snprintf(out, len, "unstick: data response 0x%02x: %s%s", (unsigned)u->response,
                 response_meaning(u->response),
                 u->busy_timeout ? "; the card was still busy afterwards" : "");
        break;
    case 2:
        if (u->r2_valid)
            snprintf(out, len, "unstick: CMD13 answered R2 0x%04x", (unsigned)u->r2);
        else
            snprintf(out, len, "unstick: CMD13 got no usable answer");
        break;
    default:
        if (!u->cmd0_tried)
            snprintf(out, len, "unstick: CMD0 not sent");
        else if (u->cmd0_r1 == 0x01)
            snprintf(out, len, "unstick: CMD0 answered idle (R1 0x01): the next 'sd mount' "
                     "starts the card");
        else if (u->cmd0_r1 == 0xFF)
            snprintf(out, len, "unstick: CMD0 got no answer");
        else
            snprintf(out, len, "unstick: CMD0 answered R1 0x%02x, not idle",
                     (unsigned)u->cmd0_r1);
        break;
    }
    return true;
}
