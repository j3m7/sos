/* sd_erase.h: Added by SOS (lib/sdcard/SOS-CHANGES.md).

What the driver's erase needs to know of the card, read from its CSD and its SD Status register
(ACMD13). No dependencies, so the host test of the driver's erase includes it as the firmware
does. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* What an erase asks of the card: CMD38's argument. */
typedef enum {
    SD_ERASE_PLAIN = 0,      /* erase: the blocks read as 0x00 or 0xFF afterwards, the card's choice */
    SD_ERASE_DISCARD = 1,    /* discard (SD 5.0): contents undefined; not available over SPI */
    SD_ERASE_FULE = 2,       /* full user area logical erase (SD 5.0): not available over SPI */
} sd_erase_kind_t;

typedef struct {
    bool erase_class;        // the CSD's command classes include 5 (erase)
    bool ssr_ok;             // the SD Status was read; the fields below are valid
    bool discard_support;    // what the card advertises (SD Status bit 313): usable in SD mode only
    bool fule_support;       // likewise, bit 312
    uint32_t au_sectors;     // the allocation unit, in 512-byte sectors; 0: the card doesn't say
    uint32_t erase_size;     // AUs one ERASE_TIMEOUT covers; 0: not given
    uint32_t erase_timeout;  // seconds to erase erase_size AUs; 0: not given
    uint32_t erase_offset;   // seconds added to any erase
} sd_erase_info_t;

/* The longest wait for one erase when the card gives no timing, in ms. */
#define SD_ERASE_FALLBACK_MS 30000u

/* How much longer the driver waits, after an erase's own time, before it calls the card stuck:
 * 10 minutes. */
#ifndef SD_ERASE_BUSY_LIMIT_MS         // a host test has a shorter one
#define SD_ERASE_BUSY_LIMIT_MS 600000u
#endif

/* Called about every 100 ms while the driver waits for an erase. The driver declares it weak:
 * a program that defines it (src/files/sdcard.c feeds a heartbeat) is called, else nothing. */
void sd_erase_busy_hook(void);

/* The most blocks ACMD23 (SET_WR_BLK_ERASE_COUNT) can name: its argument is 23 bits. */
#define SD_PRE_ERASE_MAX 0x7FFFFFu
