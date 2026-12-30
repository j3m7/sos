/* sd_card.h
Copyright 2021 Carl John Kugler III

Licensed under the Apache License, Version 2.0 (the License); you may not use
this file except in compliance with the License. You may obtain a copy of the
License at

   http://www.apache.org/licenses/LICENSE-2.0
Unless required by applicable law or agreed to in writing, software distributed
under the License is distributed on an AS IS BASIS, WITHOUT WARRANTIES OR
CONDITIONS OF ANY KIND, either express or implied. See the License for the
specific language governing permissions and limitations under the License.
*/

// Note: The model used here is one FatFS per SD card.
// Multiple partitions on a card are not supported.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
//
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): hardware/pio.h is no longer included (only
// the SDIO configuration used it).
#include "hardware/gpio.h"
#include "pico/mutex.h"
//
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): declared here for SPI/sd_card_spi.h, which
// had it from SDIO/rp2040_sdio.h.
typedef struct sd_card_t sd_card_t;
#include "SPI/my_spi.h"
#include "SPI/sd_card_spi.h"
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): DSTATUS and its bits from sd_status.h, not
// FatFs's ff.h and diskio.h.
#include "sd_status.h"
#include "sd_card_constants.h"
#include "sd_regs.h"
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): the erase.
#include "sd_erase.h"
#include "util.h"

#ifdef __cplusplus
extern "C" {
#endif

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): SPI only. The SDIO interface, its
// configuration and its allocation-unit query are cut.
typedef enum { SD_IF_NONE, SD_IF_SPI } sd_if_t;

typedef struct sd_spi_if_state_t {
    bool ongoing_mlt_blk_wrt;
    uint32_t cont_sector_wrt;
    uint32_t n_wrt_blks_reqd;
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): of the last block sent: it didn't reach the card
    // whole, or the card refused it (an abandoned one is both).
    bool block_abandoned, block_refused;
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): how the card failed blocks of a write that was
    // reported as done (0: it didn't). Every write and sync fails with it until the card is started
    // again, or the caller clears it.
    int lost_write;
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the card may be sending data: a read's, not whole
    // yet or not stopped. Between calls: it failed, and the card didn't take the stop.
    bool open_read;
} sd_spi_if_state_t;

typedef struct sd_spi_if_t {
    spi_t *spi;
    // Slave select is here instead of in spi_t because multiple SDs can share an SPI.
    uint ss_gpio;  // Slave select for this SD card
    // Drive strength levels for GPIO outputs:
    // GPIO_DRIVE_STRENGTH_2MA
    // GPIO_DRIVE_STRENGTH_4MA
    // GPIO_DRIVE_STRENGTH_8MA
    // GPIO_DRIVE_STRENGTH_12MA
    bool set_drive_strength;
    enum gpio_drive_strength ss_gpio_drive_strength;
    sd_spi_if_state_t state;
} sd_spi_if_t;

typedef struct sd_card_state_t {
    DSTATUS m_Status;       // Card status
    card_type_t card_type;  // Assigned dynamically
    CSD_t CSD;              // Card-Specific Data register.
    CID_t CID;              // Card IDentification register
    uint32_t sectors;       // Assigned dynamically

    mutex_t mutex;
    bool mounted;
    char drive_prefix[4];  // Changed by SOS (lib/sdcard/SOS-CHANGES.md): numeric prefixes only
} sd_card_state_t;

typedef struct sd_card_t sd_card_t;

// "Class" representing SD Cards
struct sd_card_t {
    sd_if_t type;  // Interface type
    sd_spi_if_t *spi_if_p;  // Changed by SOS (lib/sdcard/SOS-CHANGES.md): no longer in a union
    bool use_card_detect;
    uint card_detect_gpio;    // Card detect; ignored if !use_card_detect
    uint card_detected_true;  // Varies with card socket; ignored if !use_card_detect
    bool card_detect_use_pull;
    bool card_detect_pull_hi;

    /* The following fields are state variables and not part of the configuration.
    They are dynamically assigned. */
    sd_card_state_t state;

    DSTATUS (*init)(sd_card_t *sd_card_p);
    void (*deinit)(sd_card_t *sd_card_p);
    block_dev_err_t (*write_blocks)(sd_card_t *sd_card_p, const uint8_t *buffer,
                                    uint32_t ulSectorNumber, uint32_t blockCnt);
    block_dev_err_t (*read_blocks)(sd_card_t *sd_card_p, uint8_t *buffer,
                                   uint32_t ulSectorNumber, uint32_t ulSectorCount);
    block_dev_err_t (*sync)(sd_card_t *sd_card_p);
    uint32_t (*get_num_sectors)(sd_card_t *sd_card_p);

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the erase. erase_info() reads what the card
    // says of its erase (CSD, SD Status): true when the card has an erase command class.
    // erase() erases `count` sectors from `first` (CMD32, CMD33, CMD38), waits for the card, and
    // checks its status; `info` (from erase_info(), or NULL) gives the wait. `kind` is CMD38's
    // argument: the SPI driver does SD_ERASE_PLAIN only (DISCARD isn't supported through SPI) and
    // refuses the others with SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI before it sends anything; an
    // SD-mode (4-bit) driver can take them. A card that is still busy after its time
    // gets a long extra wait: SD_BLOCK_DEVICE_ERROR_ERASE_LATE if it finishes in it, _ERASE_BUSY
    // if not (send it nothing, and never CMD0).
    bool (*erase_info)(sd_card_t *sd_card_p, sd_erase_info_t *info);
    block_dev_err_t (*erase)(sd_card_t *sd_card_p, uint32_t first, uint32_t count,
                             const sd_erase_info_t *info, sd_erase_kind_t kind);

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a vendor read. read_vendor() sends CMD56
    // (GEN_CMD) with `arg` and reads the 512-byte block it answers with, as a single-block read
    // does; `*r1` (or NULL) is the card's R1. `arg`'s bit 0 must be 1 (a read): with it clear
    // the call is refused with SD_BLOCK_DEVICE_ERROR_REFUSED and nothing is sent, so no CMD56
    // write can be sent through it. NULL in a driver that has no such read (an SD-mode driver
    // sets its own). `unstick`, when not NULL, asks for the last resort for a card that answered
    // and sent no data (sd_vendor_unstick_t); it is refused when the driver doesn't check CRCs.
    block_dev_err_t (*read_vendor)(sd_card_t *sd_card_p, uint32_t arg, uint8_t *buffer,
                                   uint32_t *r1, sd_vendor_unstick_t *unstick);

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the pre-erase hint. Not 0: every multi-block
    // write that begins a new CMD25 is preceded by ACMD23 (SET_WR_BLK_ERASE_COUNT) with this many
    // blocks (at most 0x7FFFFF, the command's 23 bits), telling the card how many blocks the
    // transfer will cover so it can prepare them. 0 (the default): ACMD23 is never sent. Set by
    // `sd bench` only (docs/design/card-jobs.md); a write that continues an open CMD25 sends
    // nothing, and CMD24 (a single block) is not preceded by it.
    uint32_t pre_erase_blocks;

    // Useful when use_card_detect is false - call periodically to check for presence of SD card
    // Returns true if and only if SD card was sensed on the bus
    bool (*sd_test_com)(sd_card_t *sd_card_p);
};

void sd_lock(sd_card_t *sd_card_p);
void sd_unlock(sd_card_t *sd_card_p);
bool sd_is_locked(sd_card_t *sd_card_p);

bool sd_init_driver();
bool sd_card_detect(sd_card_t *sd_card_p);
void cidDmp(sd_card_t *sd_card_p, printer_t printer);
void csdDmp(sd_card_t *sd_card_p, printer_t printer);
sd_card_t *sd_get_by_drive_prefix(const char *const name);

// sd_init_driver() must be called before this:
char const *sd_get_drive_prefix(sd_card_t *sd_card_p);

#ifdef __cplusplus
}
#endif

/* [] END OF FILE */
