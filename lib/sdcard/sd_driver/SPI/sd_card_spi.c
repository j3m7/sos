/**
 * @file sd_card_spi.c
 * @brief SD Card SPI Driver
 *
 * @section License
 *
 * Copyright 2021 Carl John Kugler III
 *
 * Licensed under the Apache License, Version 2.0 (the License); you may not use
 * this file except in compliance with the License. You may obtain a copy of the
 * License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed
 * under the License is distributed on an AS IS BASIS, WITHOUT WARRANTIES OR
 * CONDITIONS OF ANY KIND, either express or implied. See the License for the
 * specific language governing permissions and limitations under the License.
 */
/*
 * This code borrows heavily from the Mbed SDBlockDevice:
 *       https://os.mbed.com/docs/mbed-os/v5.15/apis/sdblockdevice.html
 *       mbed-os/components/storage/blockdevice/COMPONENT_SD/SDBlockDevice.cpp
 *
 * Editor: Carl Kugler (carlk3@gmail.com)
 *
 * Remember your ABCs: "Always Be Cobbling!"
 */

/* mbed Microcontroller Library
 * Copyright (c) 2006-2013 ARM Limited
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Introduction
 * ------------
 * SD and MMC cards support a number of interfaces, but common to them all
 * is one based on SPI. Since we already have the mbed SPI Interface, it will
 * be used for SD cards.
 *
 * The main reference I'm using is Chapter 7, "SPI Mode" of:
 *  http://www.sdcard.org/developers/tech/sdcard/pls/Simplified_Physical_Layer_Spec.pdf
 *
 * SPI Startup
 * -----------
 * The SD card powers up in SD mode. The start-up procedure is complicated
 * by the requirement to support older SDCards in a backwards compatible
 * way with the new higher capacity variants SDHC and SDHC.
 *
 * The following figures from the specification with associated text describe
 * the SPI mode initialisation process:
 *  - Figure 7-1: SD Memory Card State Diagram (SPI mode)
 *  - Figure 7-2: SPI Mode Initialization Flow
 *
 * Firstly, a low initial clock should be selected (in the range of 100-
 * 400kHZ). After initialisation has been completed, the switch to a
 * higher clock speed can be made (e.g. 1MHz). Newer cards will support
 * higher speeds than the default _transfer_sck defined here.
 *
 * Next, note the following from the SDCard specification (note to
 * Figure 7-1):
 *
 *  In any of the cases CMD1 is not recommended because it may be difficult for
 * the host to distinguish between MultiMediaCard and SD Memory Card
 *
 * Hence CMD1 is not used for the initialisation sequence.
 *
 * The SPI interface mode is selected by asserting CS low and sending the
 * reset command (CMD0). The card will respond with a (R1) response.
 * In practice many cards initially respond with 0xff or invalid data
 * which is ignored. Data is read until a valid response is received
 * or the number of re-reads has exceeded a maximim count. If a valid
 * response is not received then the CMD0 can be retried. This
 * has been found to successfully initialise cards where the SPI master
 * (on MCU) has been reset but the SDCard has not, so the first
 * CMD0 may be lost.
 *
 * CMD8 is optionally sent to determine the voltage range supported, and
 * indirectly determine whether it is a version 1.x SD/non-SD card or
 * version 2.x. I'll just ignore this for now.
 *
 * ACMD41 is repeatedly issued to initialise the card, until "in idle"
 * (bit 0) of the R1 response goes to '0', indicating it is initialised.
 *
 * You should also indicate whether the host supports High Capicity cards,
 * and check whether the card is high capacity - i'll also ignore this.
 *
 * SPI Protocol
 * ------------
 * The SD SPI protocol is based on transactions made up of 8-bit words, with
 * the host starting every bus transaction by asserting the CS signal low. The
 * card always responds to commands, data blocks and errors.
 *
 * The protocol supports a CRC, but by default it is off (except for the
 * first reset CMD0, where the CRC can just be pre-calculated, and CMD8)
 * I'll leave the CRC off I think!
 *
 * Standard capacity cards have variable data block sizes, whereas High
 * Capacity cards fix the size of data block to 512 bytes. I'll therefore
 * just always use the Standard Capacity cards with a block size of 512 bytes.
 * This is set with CMD16.
 *
 * You can read and write single blocks (CMD17, CMD25) or multiple blocks
 * (CMD18, CMD25). For simplicity, I'll just use single block accesses. When
 * the card gets a read command, it responds with a response token, and then
 * a data token or an error.
 *
 * SPI Command Format
 * ------------------
 * Commands are 6-bytes long, containing the command, 32-bit argument, and CRC.
 *
 * +---------------+------------+------------+-----------+----------+--------------+
 * | 01 | cmd[5:0] | arg[31:24] | arg[23:16] | arg[15:8] | arg[7:0] | crc[6:0] |
 * 1 |
 * +---------------+------------+------------+-----------+----------+--------------+
 *
 * As I'm not using CRC, I can fix that byte to what is needed for CMD0 (0x95)
 *
 * All Application Specific commands shall be preceded with APP_CMD (CMD55).
 *
 * SPI Response Format
 * -------------------
 * The main response format (R1) is a status byte (normally zero). Key flags:
 *  idle - 1 if the card is in an idle state/initialising
 *  cmd  - 1 if an illegal command code was detected
 *
 *    +-------------------------------------------------+
 * R1 | 0 | arg | addr | seq | crc | cmd | erase | idle |
 *    +-------------------------------------------------+
 *
 * R1b is the same, except it is followed by a busy signal (zeros) until
 * the first non-zero byte when it is ready again.
 *
 * Data Response Token
 * -------------------
 * Every data block written to the card is acknowledged by a byte
 * response token
 *
 * +----------------------+
 * | xxx | 0 | status | 1 |
 * +----------------------+
 *              010 - OK!
 *              101 - CRC Error
 *              110 - Write Error
 *
 * Single Block Read and Write
 * ---------------------------
 *
 * Block transfers have a byte header, followed by the data, followed
 * by a 16-bit CRC. In our case, the data will always be 512 bytes.
 *
 * +------+---------+---------+- -  - -+---------+-----------+----------+
 * | 0xFE | data[0] | data[1] |        | data[n] | crc[15:8] | crc[7:0] |
 * +------+---------+---------+- -  - -+---------+-----------+----------+
 */

/* Standard includes. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
//
#include "crc.h"
#include "sd_status.h"  // Changed by SOS (lib/sdcard/SOS-CHANGES.md): was diskio.h
#include "hw_config.h"  // Hardware Configuration of the SPI and SD Card "objects"
#include "my_debug.h"
#include "delays.h"
#include "sd_card.h"
#include "sd_card_constants.h"
#include "sd_spi.h"
#include "sd_timeouts.h"
#include "util.h"
//
#include "sd_card_spi.h"

#if defined(NDEBUG) || !USE_DBG_PRINTF
#  pragma GCC diagnostic ignored "-Wunused-function"
#  pragma GCC diagnostic ignored "-Wunused-variable"
#  pragma GCC diagnostic ignored "-Wunused-parameter"
#endif

#ifndef TRACE
#  define TRACE 0
#endif

#ifndef SD_CRC_ENABLED
#define SD_CRC_ENABLED 1
#endif

#if SD_CRC_ENABLED
static bool crc_on = true;
#else
static bool crc_on = false;
#endif
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): the card accepted CMD59 (CRC on) at its last init;
// false before and after every CMD0. `crc_on` alone is the driver's wish, not the card's state.
static bool crc_card_on = false;

#define TRACE_PRINTF(fmt, args...)
//#define TRACE_PRINTF DBG_PRINTF

/**
 * @brief Control Tokens
 */
typedef enum {
    SPI_DATA_RESPONSE_MASK = 0x1F,
    SPI_DATA_ACCEPTED = 0x05,
    SPI_DATA_CRC_ERROR = 0x0B,
    SPI_DATA_WRITE_ERROR = 0x0D,
    SPI_START_BLOCK = 0xFE,
    SPI_START_BLK_MUL_WRITE = 0xFC,
    SPI_STOP_TRAN = 0xFD,
} spi_control_t;

/**
 * @brief Data Error Token Mask
 */
typedef enum {
    SPI_DATA_READ_ERROR_MASK = 0xF,
} spi_data_read_error_mask_t;

/**
 * @brief Data Error Token Flags
 */
typedef enum {
    SPI_READ_ERROR = 0x1 << 0,
    SPI_READ_ERROR_CC = 0x1 << 1,
    SPI_READ_ERROR_ECC_C = 0x1 << 2,
    SPI_READ_ERROR_OFR = 0x1 << 3,
} spi_data_read_error_t;

/**
 * @brief R1 Response Format
 */
typedef enum {
    R1_NO_RESPONSE = 0xFF,
    R1_RESPONSE_RECV = 0x80,
    R1_IDLE_STATE = 1 << 0,
    R1_ERASE_RESET = 1 << 1,
    R1_ILLEGAL_COMMAND = 1 << 2,
    R1_COM_CRC_ERROR = 1 << 3,
    R1_ERASE_SEQUENCE_ERROR = 1 << 4,
    R1_ADDRESS_ERROR = 1 << 5,
    R1_PARAMETER_ERROR = 1 << 6,
} spi_r1_response_t;

/* SIZE in Bytes */
#define PACKET_SIZE 6         /*!< SD Packet size CMD+ARG+CRC */
/**
 * @brief OCR Register Flags
 */
typedef enum {
    OCR_HCS_CCS = 0x1 << 30,
    OCR_LOW_VOLTAGE = 0x01 << 24,
    OCR_3_3V = 0x1 << 20,
} spi_ocr_register_t;

/**
 * @brief Control Command
 *
 * @param x Command
 */
#define SPI_CMD(x) (0x40 | (x & 0x3f))

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-enum"

/**
 * @brief Send a command over SPI interface
 *
 * @param sd_card_p Pointer to the sd card structure
 * @param cmd Command to send
 * @param arg Argument to send with the command
 *
 * @return The response from the card
 *
 * @details
 * This function sends a command over the SPI interface and waits for the
 * response. The command is prepared by setting the correct bits in the packet
 * and calculating the CRC if necessary. The command is then sent and the
 * response is received and returned.
 *
 * @note
 * For CMD12_STOP_TRANSMISSION, the first byte received is a stuff byte and
 * should be discarded.
 */
static uint8_t sd_cmd_spi(sd_card_t *sd_card_p, cmdSupported cmd, uint32_t arg) {
    uint8_t cmd_packet[PACKET_SIZE] = {
        SPI_CMD(cmd),
        (arg >> 24),
        (arg >> 16),
        (arg >> 8),
        (arg >> 0),
    };

    if (crc_on) {
        cmd_packet[5] = (crc7(cmd_packet, 5) << 1) | 0x01;
    } else {
        // CMD0 is executed in SD mode, hence should have correct CRC
        // CMD8 CRC verification is always enabled
        switch (cmd) {
            case CMD0_GO_IDLE_STATE:
                cmd_packet[5] = 0x95;
                break;
            case CMD8_SEND_IF_COND:
                cmd_packet[5] = 0x87;
                break;
            default:
                // Make sure bit 0-End bit is high
                cmd_packet[5] = 0xFF;
                break;
        }
    }
    // send a command
    for (size_t i = 0; i < PACKET_SIZE; i++) {
        sd_spi_write(sd_card_p, cmd_packet[i]);
    }

    // The received byte immediately following CMD12 is a stuff byte,
    // it should be discarded before receive the response of the CMD12.
    if (CMD12_STOP_TRANSMISSION == cmd) {
        sd_spi_write(sd_card_p, SPI_FILL_CHAR);
    }

    // Loop for response: Response is sent back within command response time
    // (NCR), 0 to 8 bytes for SDC
    uint8_t response;
    for (size_t i = 0; i < 0x10; i++) {
        response = sd_spi_read(sd_card_p);
        // Got the response
        if (!(response & R1_RESPONSE_RECV)) {
            break;
        }
    }

    return response;
}
#pragma GCC diagnostic pop

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): #1118, one time limit for what goes wrong in a write.
// From a failed block until a block has got through again, every wait of sd_write_blocks() ends at
// the limit, the retries' too. All such times of one call share one allowance, which nothing
// refills: at the first failure, what is left of SD_WRITE_LIMIT_MS since the call began, and
// SD_WRITE_LATE_MS at least. (Core 0's watchdog is at 8 s.)
#define SD_WRITE_LIMIT_MS 5000u
#define SD_WRITE_LATE_MS 1000u
// A stop that a busy card is still owed (stop_wr_tran()): the mark, no sector's number, and the
// wait of the calls that come after.
#define SD_STOP_OWED UINT32_MAX
#define SD_OWED_STOP_MS 250u
static struct { bool failed, failing; uint32_t began, since, left; } write_time;

static void write_time_start(void) {
    write_time.failed = write_time.failing = false;
    write_time.began = millis();
}
static void write_time_end(void) { write_time.failing = false; }
// What is left of the allowance, while failing.
static uint32_t write_left(void) {
    const uint32_t spent = millis() - write_time.since;
    return spent < write_time.left ? write_time.left - spent : 0;
}
// A block failed; `waited` ms went by before that showed, which a later failure pays for.
static void write_failing(uint32_t waited) {
    if (write_time.failing) return;
    write_time.since = millis();
    if (write_time.failed) {
        write_time.left -= waited < write_time.left ? waited : write_time.left;
    } else {
        const uint32_t ran = write_time.since - write_time.began;
        write_time.left = ran < SD_WRITE_LIMIT_MS - SD_WRITE_LATE_MS ? SD_WRITE_LIMIT_MS - ran
                                                                    : SD_WRITE_LATE_MS;
    }
    write_time.failed = write_time.failing = true;
}
// A block got through: the waits are the usual ones again.
static void write_recovered(void) {
    if (!write_time.failing) return;
    write_time.left = write_left();
    write_time.failing = false;
}
static bool write_late(void) { return write_time.failing && !write_left(); }
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): a limit on what a card may keep a caller waiting, set
// by sd_wait_budget(). Two bounds, both of `ms`: the time since the last progress, and the sum of
// the waits that failed. One that ended well costs nothing, however late: a long mount may have many.
static struct {
    uint32_t ms, left, since;  // ms 0: no limit
    bool cut;                  // the wait going on has less than its own timeout
    bool spent;                // one like that failed
} budget;

void sd_wait_budget(uint32_t ms) {
    budget.ms = budget.left = ms;
    budget.since = millis();
    budget.cut = budget.spent = false;
}
void sd_wait_raise(uint32_t ms) {
    if (!budget.ms || ms <= budget.ms) return;
    budget.left += ms - budget.ms;
    budget.ms = ms;
}
void sd_wait_progress(void) { budget.since = millis(); }
bool sd_wait_spent(void) { return budget.spent; }
// The same for one turn of the caller's loop, when no budget is set: sd_wait_turn().
static struct { uint32_t ms, failed, unfed; } turn;  // unfed: as last seen
// What a card that works may take, by the SD specification (Physical Layer, "Read, Write and Erase
// Timeout Conditions", the high capacity cards' fixed times): 100 ms to the first byte of a read,
// 500 ms busy after a write (SDXC; 250 ms for SDHC). A wait after a failed one gets at least this.
#define SD_WAIT_DATA_MS 100u
#define SD_WAIT_BUSY_MS 500u
// The last part of the turn's time is kept for waits of those lengths.
#define SD_WAIT_KEPT_MS 1000u
uint32_t sd_wait_unfed_hook(void) __attribute__((weak));

void sd_wait_turn(uint32_t ms) {
    turn.ms = ms;
    turn.failed = turn.unfed = 0;
}
// A turn may be long and feed the watchdog itself: what failed before a feed no longer counts.
static uint32_t turn_unfed(void) {
    const uint32_t unfed = turn.ms && sd_wait_unfed_hook ? sd_wait_unfed_hook() : SD_WAIT_NO_LIMIT;
    if (SD_WAIT_NO_LIMIT == unfed) return unfed;
    if (unfed < turn.unfed) turn.failed = 0;
    turn.unfed = unfed;
    return unfed;
}
uint32_t sd_wait_turn_failed(void) {
    return SD_WAIT_NO_LIMIT == turn_unfed() ? 0 : turn.failed;
}
static uint32_t turn_limit(uint32_t timeout, uint32_t least) {
    const uint32_t unfed = turn_unfed();
    if (SD_WAIT_NO_LIMIT == unfed) return timeout;
    uint32_t most = unfed < turn.ms ? turn.ms - unfed : 0;
    if (!turn.failed) {  // none has failed: a card that is only slow isn't given up
        if (most < least) most = least;
    } else if (most > SD_WAIT_KEPT_MS + least) {
        most -= SD_WAIT_KEPT_MS;
    } else if (most > least) {
        most = least;
    }
    return timeout < most ? timeout : most;
}

// A wait that ended badly, begun at `start`.
static void wait_failed(uint32_t start) {
    const uint32_t waited = millis() - start;
    if (budget.ms) budget.left -= waited < budget.left ? waited : budget.left;
    if (SD_WAIT_NO_LIMIT != turn_unfed()) turn.failed += waited;
}
static void wait_done(uint32_t start, bool ok) {
    if (ok) return;
    if (budget.ms && budget.cut) budget.spent = true;
    wait_failed(start);
}
// `timeout`, or what is left of the write's allowance, of the budget or of the turn. `least`: what
// a card that works may need for this wait.
static uint32_t wait_limit(uint32_t timeout, uint32_t least) {
    if (budget.ms) {
        const uint32_t gone = millis() - budget.since;
        const uint32_t still = gone < budget.ms ? budget.ms - gone : 0;
        const uint32_t most = still < budget.left ? still : budget.left;
        budget.cut = timeout > most;
        if (budget.cut) timeout = most;
    } else {
        timeout = turn_limit(timeout, least);
    }
    if (!write_time.failing) return timeout;
    const uint32_t left = write_left();
    return timeout < left ? timeout : left;
}

/**
 * @brief Wait for the SD card to be ready for the next command.
 *
 * Sends dummy clocks with DI held high until the card releases the DO line.
 *
 * @param sd_card_p Pointer to the sd_card_t struct.
 * @param timeout The maximum time to wait for the card to become ready.
 *
 * @return true if the card is ready, false otherwise.
 */
static bool sd_wait_ready(sd_card_t *sd_card_p, uint32_t timeout) {
    char resp;
    timeout = wait_limit(timeout, SD_WAIT_BUSY_MS);  // Changed by SOS

    // Keep sending dummy clocks with DI held high until the card releases the
    // DO line
    uint32_t start = millis();
    do {
        resp = sd_spi_write_read(sd_card_p, 0xFF);
    } while (resp != 0xFF && millis() - start < timeout);
    wait_done(start, resp == 0xFF);  // Changed by SOS
    /* Checking for 0xFF provides a little extra margin to 
    make sure that DO has gone high and stayed there.
    (the alternative is to accept the first non-zero byte) */
    if (resp != 0xFF) DBG_PRINTF("%s failed\n", __FUNCTION__);

    // Return success/failure
    return (0xFF == resp);
}

/* Locks the SD card and acquires its SPI
Potential optimization: the SPI could be locked separately,
so if there are multiple SD cards on one SPI,
another SD card could use the SPI during any gaps
in the first SD card's utilization.
However, these gaps are generally small.
*/
static void sd_acquire(sd_card_t *sd_card_p) {
    sd_lock(sd_card_p);
    sd_spi_acquire(sd_card_p);
}
static void sd_release(sd_card_t *sd_card_p) {
    sd_spi_release(sd_card_p);
    sd_unlock(sd_card_p);
}

#if TRACE
static const char *cmd2str(const cmdSupported cmd) {
    switch (cmd) {
        default:
            return "CMD_NOT_SUPPORTED";
        case CMD0_GO_IDLE_STATE:
            return "CMD0_GO_IDLE_STATE";
        case CMD1_SEND_OP_COND:
            return "CMD1_SEND_OP_COND";
        case CMD6_SWITCH_FUNC:
            return "CMD6_SWITCH_FUNC";
        case CMD8_SEND_IF_COND:
            return "CMD8_SEND_IF_COND";
        case CMD9_SEND_CSD:
            return "CMD9_SEND_CSD";
        case CMD10_SEND_CID:
            return "CMD10_SEND_CID";
        case CMD12_STOP_TRANSMISSION:
            return "CMD12_STOP_TRANSMISSION";
        case CMD13_SEND_STATUS:
            return "CMD13_SEND_STATUS or ACMD6_SET_BUS_WIDTH or "
                   "ACMD13_SD_STATUS";
        case CMD16_SET_BLOCKLEN:
            return "CMD16_SET_BLOCKLEN";
        case CMD17_READ_SINGLE_BLOCK:
            return "CMD17_READ_SINGLE_BLOCK";
        case CMD18_READ_MULTIPLE_BLOCK:
            return "CMD18_READ_MULTIPLE_BLOCK";
        case CMD24_WRITE_BLOCK:
            return "CMD24_WRITE_BLOCK";
        case CMD25_WRITE_MULTIPLE_BLOCK:
            return "CMD25_WRITE_MULTIPLE_BLOCK";
        case CMD27_PROGRAM_CSD:
            return "CMD27_PROGRAM_CSD";
        case CMD32_ERASE_WR_BLK_START_ADDR:
            return "CMD32_ERASE_WR_BLK_START_ADDR";
        case CMD33_ERASE_WR_BLK_END_ADDR:
            return "CMD33_ERASE_WR_BLK_END_ADDR";
        case CMD38_ERASE:
            return "CMD38_ERASE";
        case CMD55_APP_CMD:
            return "CMD55_APP_CMD";
        case CMD56_GEN_CMD:
            return "CMD56_GEN_CMD";
        case CMD58_READ_OCR:
            return "CMD58_READ_OCR";
        case CMD59_CRC_ON_OFF:
            return "CMD59_CRC_ON_OFF";
        // case ACMD6_SET_BUS_WIDTH:
        // case ACMD13_SD_STATUS:
        case ACMD22_SEND_NUM_WR_BLOCKS:
            return "ACMD22_SEND_NUM_WR_BLOCKS";
        case ACMD23_SET_WR_BLK_ERASE_COUNT:
            return "ACMD23_SET_WR_BLK_ERASE_COUNT";
        case ACMD41_SD_SEND_OP_COND:
            return "ACMD41_SD_SEND_OP_COND";
        case ACMD42_SET_CLR_CARD_DETECT:
            return "ACMD42_SET_CLR_CARD_DETECT";
        case ACMD51_SEND_SCR:
            return "ACMD51_SEND_SCR";
    }
}
#endif

/**
 * @brief Check the response of the card status command (CMD13) and set
 * the status bit accordingly.
 *
 * @param response The response of the card status command (CMD13).
 *
 * @return The status of the SD card.
 */
static int chk_CMD13_response(uint32_t response) {
    int32_t status = 0;
    DBG_PRINTF("Card Status: R2: 0x%" PRIx32 "\n", response);
    if (response & 0x01 << 0) {
        DBG_PRINTF("Card is Locked\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (response & 0x01 << 1) {
        DBG_PRINTF("WP Erase Skip, Lock/Unlock Cmd Failed\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED;
    }
    if (response & 0x01 << 2) {
        DBG_PRINTF("Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (response & 0x01 << 3) {
        DBG_PRINTF("CC Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (response & 0x01 << 4) {
        DBG_PRINTF("Card ECC Failed\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (response & 0x01 << 5) {
        DBG_PRINTF("WP Violation\n");
        status |= SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED;
    }
    if (response & 0x01 << 6) {
        DBG_PRINTF("Erase Param\n");
        status |= SD_BLOCK_DEVICE_ERROR_ERASE;
    }
    if (response & 0x01 << 7) {
        DBG_PRINTF("Out of Range, CSD_Overwrite\n");
        status |= SD_BLOCK_DEVICE_ERROR_PARAMETER;
    }
    if (response & 0x01 << 8) {
        DBG_PRINTF("In Idle State\n");
        status |= SD_BLOCK_DEVICE_ERROR_NONE;
    }
    if (response & 0x01 << 9) {
        DBG_PRINTF("Erase Reset\n");
        status |= SD_BLOCK_DEVICE_ERROR_ERASE;
    }
    if (response & 0x01 << 10) {
        DBG_PRINTF("Illegal Command\n");
        status |= SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
    }
    if (response & 0x01 << 11) {
        DBG_PRINTF("Com CRC Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_CRC;
    }
    if (response & 0x01 << 12) {
        DBG_PRINTF("Erase Sequence Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_ERASE;
    }
    if (response & 0x01 << 13) {
        DBG_PRINTF("Address Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_PARAMETER;
    }
    if (response & 0x01 << 14) {
        DBG_PRINTF("Parameter Error\n");
        status |= SD_BLOCK_DEVICE_ERROR_PARAMETER;
    }
    return status;
}

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): the end of a read that failed.
//
// While `open_read` is set the card may be sending, or about to: it takes nothing but CMD12 then,
// and its data can look like the answer to a command, or be taken for another read's. CMD12's own
// answer may be such a byte too, so what counts is that nothing comes after it. A card that sends
// blocks shows in SD_QUIET_BYTES, one block with its token and CRC16, unless the next one is later
// than SD_QUIET_MS. (The specification lets a block take 100 ms; a caller may have many failed reads
// in one turn, and this time is in no limit.)
#define SD_QUIET_BYTES 520
#define SD_QUIET_MS 10
// NONE: no read is open, or the card took the stop. UNSUPPORTED: it says that there was nothing to
// stop, or has another error, and is quiet. NO_RESPONSE: it doesn't answer; or it still sends or is
// busy, and the read stays open. `owed`: that was so before, and this call's caller has not much
// time.
static block_dev_err_t stop_open_read(sd_card_t *sd_card_p, bool owed) {
    bool *open = &sd_card_p->spi_if_p->state.open_read;
    if (!*open) return SD_BLOCK_DEVICE_ERROR_NONE;
    for (unsigned i = owed ? 1 : sd_timeouts.sd_command_retries; i; i--) {
        const uint8_t r1 = sd_cmd_spi(sd_card_p, CMD12_STOP_TRANSMISSION, 0);
        if (!sd_wait_ready(sd_card_p, owed ? SD_OWED_STOP_MS : sd_timeouts.sd_command)) break;
        const uint32_t start = millis();
        unsigned quiet = 0;
        while ((quiet < SD_QUIET_BYTES || millis() - start < SD_QUIET_MS) &&
               0xFF == sd_spi_read(sd_card_p))
            quiet++;
        if (quiet < SD_QUIET_BYTES || millis() - start < SD_QUIET_MS) continue;
        *open = false;
        if (r1 & R1_RESPONSE_RECV) return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
        return r1 ? SD_BLOCK_DEVICE_ERROR_UNSUPPORTED : SD_BLOCK_DEVICE_ERROR_NONE;
    }
    return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-enum"

/**
 * @brief Send a command to the SD card.
 * @param sd_card_p pointer to sd_card_t structure
 * @param cmd command to send
 * @param arg argument for the command
 * @param isAcmd true if this is an application command
 * @param resp pointer to a uint32_t to save the response
 * @return error code
 *
 * This function sends a command to the SD card and waits for the response.
 * It will retry the command up to sd_timeouts.sd_command_retries times if there is no response.
 * The response is stored in the @p resp variable if it is not NULL.
 * The function will return SD_BLOCK_DEVICE_ERROR_NONE if the command was successful,
 * SD_BLOCK_DEVICE_ERROR_NO_RESPONSE if there was no response,
 * SD_BLOCK_DEVICE_ERROR_CRC if there was a CRC error,
 * SD_BLOCK_DEVICE_ERROR_UNSUPPORTED if the command was not supported,
 * SD_BLOCK_DEVICE_ERROR_PARAMETER if there was a parameter error,
 * SD_BLOCK_DEVICE_ERROR_ERASE if there was an erase error.
 */
static block_dev_err_t sd_cmd(sd_card_t *sd_card_p, const cmdSupported cmd, uint32_t arg,
                              bool isAcmd, uint32_t *resp) {
    //    TRACE_PRINTF("%s(%s(0x%08lx)): ", __FUNCTION__, cmd2str(cmd), arg);
    myASSERT(sd_is_locked(sd_card_p));
    myASSERT(0 == gpio_get(sd_card_p->spi_if_p->ss_gpio));

    int32_t status = SD_BLOCK_DEVICE_ERROR_NONE;
    uint32_t response = 0;

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a card that a read left sending is stopped first.
    if (CMD12_STOP_TRANSMISSION != cmd && CMD0_GO_IDLE_STATE != cmd) {
        (void)stop_open_read(sd_card_p, true);
        if (sd_card_p->spi_if_p->state.open_read) return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    }

    // No need to wait for card to be ready when sending the stop command
    if (CMD12_STOP_TRANSMISSION != cmd && CMD0_GO_IDLE_STATE != cmd) {
        if (false == sd_wait_ready(sd_card_p, sd_timeouts.sd_command)) {
            DBG_PRINTF("Card not ready yet\n");
            return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
        }
    }
    for (unsigned i = 0; i < sd_timeouts.sd_command_retries; i++) {
        // Send CMD55 for APP command first
        if (isAcmd) {
            response = sd_cmd_spi(sd_card_p, CMD55_APP_CMD, 0x0);
            // Wait for card to be ready after CMD55
            if (false == sd_wait_ready(sd_card_p, sd_timeouts.sd_command)) {
                DBG_PRINTF("Card not ready yet\n");
            }
        }
        // Send command over SPI interface
        response = sd_cmd_spi(sd_card_p, cmd, arg);
        if (R1_NO_RESPONSE == response) {
            DBG_PRINTF("No response CMD:%d\n", cmd);
            // Re-try command
            continue;
        }
        break;
    }
    // Pass the response to the command call if required
    if (NULL != resp) {
        *resp = response;
    }
    // Process the response R1  : Exit on CRC/Illegal command error/No response
    if (R1_NO_RESPONSE == response) {
        DBG_PRINTF("No response CMD:%d response: 0x%" PRIx32 "\n", cmd, response);
        return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    }
    if (response & R1_COM_CRC_ERROR && ACMD23_SET_WR_BLK_ERASE_COUNT != cmd) {
        DBG_PRINTF("CRC error CMD:%d response 0x%" PRIx32 "\n", cmd, response);
        return SD_BLOCK_DEVICE_ERROR_CRC;  // CRC error
    }
    if (response & R1_ILLEGAL_COMMAND) {
        if (ACMD23_SET_WR_BLK_ERASE_COUNT != cmd)
            DBG_PRINTF("Illegal command CMD:%d response 0x%" PRIx32 "\n", cmd, response);
        if (CMD8_SEND_IF_COND == cmd) {
            // Illegal command is for Ver1 or not SD Card
            sd_card_p->state.card_type = CARD_UNKNOWN;
        }
        return SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;  // Command not supported
    }

    //	DBG_PRINTF("CMD:%d \t arg:0x%" PRIx32 " \t Response:0x%" PRIx32 "\n",
    // cmd, arg, response);
    // Set status for other errors
    if ((response & R1_ERASE_RESET) || (response & R1_ERASE_SEQUENCE_ERROR)) {
        status = SD_BLOCK_DEVICE_ERROR_ERASE;  // Erase error
    } else if ((response & R1_ADDRESS_ERROR) || (response & R1_PARAMETER_ERROR)) {
        // Misaligned address / invalid address block length
        status = SD_BLOCK_DEVICE_ERROR_PARAMETER;
    }

    // Get rest of the response part for other commands
    switch (cmd) {
        case CMD8_SEND_IF_COND:  // Response R7
            DBG_PRINTF("V2-Version Card\n");
            sd_card_p->state.card_type = SDCARD_V2;  // fallthrough
            // Note: No break here, need to read rest of the response
        case CMD58_READ_OCR:  // Response R3
            response = (sd_spi_read(sd_card_p) << 24);
            response |= (sd_spi_read(sd_card_p) << 16);
            response |= (sd_spi_read(sd_card_p) << 8);
            response |= sd_spi_read(sd_card_p);
            DBG_PRINTF("R3/R7: 0x%" PRIx32 "\n", response);
            break;
        case CMD12_STOP_TRANSMISSION:  // Response R1b
        case CMD38_ERASE:
            sd_wait_ready(sd_card_p, sd_timeouts.sd_command);
            break;
        case CMD13_SEND_STATUS:  // Response R2
            response <<= 8;
            response |= sd_spi_read(sd_card_p);
            if (response) status = chk_CMD13_response(response);
        default:;
    }
    // Pass the updated response to the command
    if (NULL != resp) {
        *resp = response;
    }
    return status;
}
#pragma GCC diagnostic pop

/* R7 response pattern for CMD8 */
#define CMD8_PATTERN (0xAA)

/**
 * @brief Send CMD8 to check if the card supports version 2.0 of the SD spec.
 *
 * @param sd_card_p Pointer to the SD card information structure.
 * @return sd_block_dev_err_t Returns SD_BLOCK_DEVICE_ERROR_NONE if the card
 * supports version 2.0 of the SD spec, SD_BLOCK_DEVICE_ERROR_UNSUPPORTED if the
 * card does not support version 2.0 of the SD spec, or other error codes as
 * defined in sd_block_dev_err_t.
 *
 * @details CMD8 is sent to check if the card supports version 2.0 of the SD
 * spec. The response from the card is checked to see if the card supports
 * version 2.0 of the SD spec. If the card does not support version 2.0 of the SD
 * spec, the card type is set to CARD_UNKNOWN and the card is considered
 * unreadable.
 */
static block_dev_err_t sd_cmd8(sd_card_t *sd_card_p) {
    uint32_t arg = (CMD8_PATTERN << 0);  // [7:0]check pattern
    uint32_t response = 0;
    int32_t status = SD_BLOCK_DEVICE_ERROR_NONE;

    arg |= (0x1 << 8);  // 2.7-3.6V             // [11:8]supply voltage(VHS)

    status = sd_cmd(sd_card_p, CMD8_SEND_IF_COND, arg, false, &response);
    // Verify voltage and pattern for V2 version of card
    if ((SD_BLOCK_DEVICE_ERROR_NONE == status) && (SDCARD_V2 == sd_card_p->state.card_type)) {
        // If check pattern is not matched, CMD8 communication is not valid
        if ((response & 0xFFF) != arg) {
            DBG_PRINTF("CMD8 Pattern mismatch 0x%" PRIx32 " : 0x%" PRIx32 "\n", arg, response);
            sd_card_p->state.card_type = CARD_UNKNOWN;
            status = SD_BLOCK_DEVICE_ERROR_UNUSABLE;
        }
    }
    return status;
}

static block_dev_err_t read_answer(sd_card_t *sd_card_p, uint8_t *buffer, uint32_t length);

/**
 * @brief Get the number of sectors on an SD card.
 *
 * @param sd_card_p A pointer to the sd_card_t structure for the card.
 *
 * @return The number of sectors on the card, or 0 if an error occurred.
 *
 * @details This function sends a CMD9 command to the card to get the Card Specific
 * Data (CSD) and then extracts the number of sectors from the CSD.
 */
static uint32_t in_sd_spi_sectors(sd_card_t *sd_card_p) {
    // CMD9, Response R2 (R1 byte + 16-byte block read)
    if (sd_cmd(sd_card_p, CMD9_SEND_CSD, 0x0, false, 0) != 0x0) {
        DBG_PRINTF("Didn't get a response from the disk\n");
        return 0;
    }
    if (read_answer(sd_card_p, sd_card_p->state.CSD, 16) != 0) {
        DBG_PRINTF("Couldn't read CSD response from disk\n");
        return 0;
    }
    return CSD_sectors(sd_card_p->state.CSD);
}
/**
 * @brief Get the number of sectors on an SD card.
 *
 * @param sd_card_p A pointer to the sd_card_t structure for the card.
 *
 * @return The number of sectors on the card, or 0 if an error occurred.
 *
 * @details This function gets the number of sectors by first acquiring the card,
 *          then calling in_sd_spi_sectors to get the number of sectors, and finally
 *          releasing the card.
 */
uint32_t sd_spi_sectors(sd_card_t *sd_card_p) {
    sd_acquire(sd_card_p);
    uint32_t sectors = in_sd_spi_sectors(sd_card_p);
    sd_release(sd_card_p);
    return sectors;
}

/**
 * @brief Wait for the card to become ready and send a given token.
 *
 * @param sd_card_p A pointer to the sd_card_t structure for the card.
 * @param token The token to be sent once the card is ready.
 *
 * @return SD_BLOCK_DEVICE_ERROR_NONE when the token came; _READ when the card sent a data error
 *         token in its place; _NO_RESPONSE when neither came in time. (Changed by SOS)
 *
 * @details The function waits until the card is ready and then sends the given
 *          token. If the card doesn't become ready within the timeout period,
 *          the function returns false.
 */
static block_dev_err_t sd_wait_token(sd_card_t *sd_card_p, uint8_t token) {
    //TRACE_PRINTF("%s(0x%02x)\n", __FUNCTION__, token);

    uint32_t start = millis();
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the limit, and the data error token (0000xxxx,
    // one of the bits set), after which no data comes. (0x00 is a card that holds DO low.)
    const uint32_t timeout = wait_limit(sd_timeouts.sd_command, SD_WAIT_DATA_MS);
    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    do {
        const uint8_t got = sd_spi_read(sd_card_p);
        if (token == got) return SD_BLOCK_DEVICE_ERROR_NONE;
        if (got && !(got & 0xF0)) status = SD_BLOCK_DEVICE_ERROR_READ;
    } while (SD_BLOCK_DEVICE_ERROR_NO_RESPONSE == status && millis() - start < timeout);
    if (SD_BLOCK_DEVICE_ERROR_READ == status)
        wait_failed(start);  // the card's own answer: no budget cut it short
    else
        wait_done(start, false);

    DBG_PRINTF("sd_wait_token: no data\n");
    return status;
}

static bool chk_crc16(uint8_t *buffer, size_t length, uint16_t crc) {
    if (crc_on) {
        uint16_t crc_result;
        // Compute and verify checksum
        crc_result = crc16(buffer, length);
        if (crc_result != crc)
            DBG_PRINTF("%s: Invalid CRC received: 0x%" PRIx16 " computed: 0x%" PRIx16 "\n",
                    __func__, crc, crc_result);
        return (crc_result == crc);
    }
    return true;
}

#define SPI_START_BLOCK (0xFE) /* For Single Block Read/Write and Multiple Block Read */

static block_dev_err_t stop_wr_tran(sd_card_t *sd_card_p);

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): `sd fault stop`, test builds only. Called once a
// multi-block write whose blocks were all taken is stopped, the card's status read: true takes it
// for a status that says that the write failed. Weak: where nothing defines it (every release),
// nothing is called.
bool sd_stop_fail_hook(void) __attribute__((weak));

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): stop an open write, for any call that doesn't go on
// with it. The card says once (CMD13) that it failed to program blocks of that write, which was
// reported as done: that is kept in lost_write, and is no error of this call's unless it is a write
// or a sync, which fail with it from then on. An error is returned only for a card too busy to take
// the stop, which is still owed.
static block_dev_err_t stop_open_write(sd_card_t *sd_card_p) {
    sd_spi_if_state_t *st = &sd_card_p->spi_if_p->state;
    if (!st->ongoing_mlt_blk_wrt) return SD_BLOCK_DEVICE_ERROR_NONE;
    block_dev_err_t status = stop_wr_tran(sd_card_p);
    if (st->ongoing_mlt_blk_wrt) return status;
    if (SD_BLOCK_DEVICE_ERROR_NONE == status && sd_stop_fail_hook && sd_stop_fail_hook())
        status = SD_BLOCK_DEVICE_ERROR_WRITE;
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) st->lost_write = status;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t read_bytes(sd_card_t *sd_card_p, uint8_t *buffer, uint32_t length) {
    uint16_t crc;

    // read until start byte (0xFE)
    const block_dev_err_t got = sd_wait_token(sd_card_p, SPI_START_BLOCK);  // Changed by SOS
    if (SD_BLOCK_DEVICE_ERROR_NONE != got) {
        DBG_PRINTF("%s:%d Read timeout\n", __func__, __LINE__);
        return got;
    }
    bool ok = sd_spi_transfer(sd_card_p, NULL, buffer, length);
    if (!ok) return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;

    // Read the CRC16 checksum for the data block
    crc = (sd_spi_read(sd_card_p) << 8);
    crc |= sd_spi_read(sd_card_p);

    if (!chk_crc16(buffer, length, crc)) {
        DBG_PRINTF("%s: Invalid CRC received: 0x%" PRIx16 "\n", __func__, crc);
        return SD_BLOCK_DEVICE_ERROR_CRC;
    }
    return 0;
}
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): read_bytes() for the data that a command answers with.
// If they didn't come whole, the card may still send them.
static block_dev_err_t read_answer(sd_card_t *sd_card_p, uint8_t *buffer, uint32_t length) {
    const block_dev_err_t status = read_bytes(sd_card_p, buffer, length);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status && SD_BLOCK_DEVICE_ERROR_CRC != status) {
        sd_card_p->spi_if_p->state.open_read = true;
        (void)stop_open_read(sd_card_p, false);
    }
    return status;
}

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): `sd fault spoil`, test builds only. Called with every
// block of a read, before its CRC is checked. Weak: where nothing defines it (every release),
// nothing is called.
void sd_block_read_hook(uint8_t *block) __attribute__((weak));
/**
 * @brief Read a block of data from the SD card.
 *
 * @param sd_card_p pointer to sd_card_t structure
 * @param buffer pointer to the buffer to store the data
 * @param data_address the address of the block to read
 * @param num_rd_blks the number of blocks to read
 *
 * @return error code
 *
 * @details
 * This function checks if the SD card is initialized and has a valid disk,
 * and if the number of blocks to read is not zero and is within the range of
 * the card's sectors. If not, it returns SD_BLOCK_DEVICE_ERROR_PARAMETER.
 * It then sends a command to receive data based on
 * the number of blocks to read. It reads the data from the SD card and checks
 * the CRC16 checksum for each block. If the two match, the function continues
 * to the next block. If the number of blocks to read is greater than 1, it
 * sends CMD12 to stop the transmission after all blocks have been
 * read. It then checks the CRC16 checksum for the last block and returns the
 * error code.
 */
static block_dev_err_t in_sd_read_blocks(sd_card_t *sd_card_p, uint8_t *buffer,
                                         const uint32_t data_address,
                                         const uint32_t num_rd_blks) {
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    if (!num_rd_blks) return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    if (data_address + num_rd_blks > sd_card_p->state.sectors)
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;

    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NONE;

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): any ongoing multiple block write transmission was
    // stopped by sd_read_blocks(), once.

    // Send command to receive data
    if (num_rd_blks == 1)
        status = sd_cmd(sd_card_p, CMD17_READ_SINGLE_BLOCK, data_address, false, 0);
    else
        status = sd_cmd(sd_card_p, CMD18_READ_MULTIPLE_BLOCK, data_address, false, 0);
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): until the card has sent the block, or was stopped.
    // After an error as well: the answer may have been misread.
    sd_card_p->spi_if_p->state.open_read = true;
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;

    /* Optimization:
    While the DMA is busy transfering the block data,
    use the some of the wait time to check the CRC
    for the previous block.
    */
    uint16_t prev_block_crc = 0;
    uint8_t *prev_buffer_addr = 0;
    uint32_t blk_cnt = num_rd_blks;

    // receive the data : one block at a time
    while (blk_cnt) {
        // read until start byte (0xFE)
        status = sd_wait_token(sd_card_p, SPI_START_BLOCK);  // Changed by SOS
        if (SD_BLOCK_DEVICE_ERROR_NONE != status) {
            DBG_PRINTF("%s:%d Read timeout\n", __func__, __LINE__);
            return status;
        }
        // read data
        sd_spi_transfer_start(sd_card_p, NULL, buffer, sd_block_size);

        // Check the CRC16 checksum for the previous data block
        if (prev_buffer_addr) {
            // Check previous block's CRC:
            if (!chk_crc16(prev_buffer_addr, sd_block_size, prev_block_crc)) {
                DBG_PRINTF("%s: Invalid CRC received: 0x%" PRIx16 "\n", __func__,
                           prev_block_crc);
                status = SD_BLOCK_DEVICE_ERROR_CRC;  // Changed by SOS: returned below
            }
        }

        uint32_t timeout = calculate_transfer_time_ms(sd_card_p->spi_if_p->spi, sd_block_size);
        bool ok = sd_spi_transfer_wait_complete(sd_card_p, timeout);
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the previous block's error, only now that no
        // transfer is running: the stop is sent next.
        if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;
        if (!ok) return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
        if (sd_block_read_hook) sd_block_read_hook(buffer);

        // Read the CRC16 checksum for the data block
        prev_block_crc = sd_spi_read(sd_card_p) << 8;
        prev_block_crc |= sd_spi_read(sd_card_p);
        prev_buffer_addr = buffer;
        buffer += sd_block_size;
        --blk_cnt;
    }

    if (num_rd_blks > 1) {
        // Send CMD12(0x00000000) to stop the transmission for multi-block transfer
        status = sd_cmd(sd_card_p, CMD12_STOP_TRANSMISSION, 0x0, false, 0);
        if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;
    } else {  // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
        sd_card_p->spi_if_p->state.open_read = false;  // (that stop may be lost: see below)
    }
    // Check final block's CRC:
    if (!chk_crc16(prev_buffer_addr, sd_block_size, prev_block_crc)) {
        DBG_PRINTF("%s: Invalid CRC received: 0x%" PRIx16 "\n", __func__, prev_block_crc);
        return SD_BLOCK_DEVICE_ERROR_CRC;
    }
    sd_card_p->spi_if_p->state.open_read = false;  // Changed by SOS
    return status;
}
static block_dev_err_t sd_read_blocks(sd_card_t *sd_card_p, uint8_t *buffer,
                                      uint32_t data_address, uint32_t num_rd_blks) {
    TRACE_PRINTF("sd_read_blocks(0x%p, 0x%lx, 0x%lx)\n", buffer, data_address, num_rd_blks);
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a multi-block read never takes in the card's
    // last sector. The card's read-ahead runs past the end, its stop (CMD12) answers "parameter
    // error", and a read retried after that gets no data near the end until the card is started
    // again. The sectors before it are read as one, then the last alone.
    if (num_rd_blks > 1 &&
        (uint64_t)data_address + num_rd_blks == (uint64_t)sd_card_p->state.sectors) {
        block_dev_err_t first = sd_read_blocks(sd_card_p, buffer, data_address, num_rd_blks - 1);
        if (first != SD_BLOCK_DEVICE_ERROR_NONE)
            return first;
        return sd_read_blocks(sd_card_p, buffer + (num_rd_blks - 1) * sd_block_size,
                              data_address + num_rd_blks - 1, 1);
    }
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    sd_acquire(sd_card_p);
    unsigned retries = sd_timeouts.sd_command_retries;
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): an open write is stopped here, once and before any
    // try. A card still busy, and owed the stop: nothing is read.
    block_dev_err_t status = stop_open_write(sd_card_p);
    // Nor from one that an earlier read left sending, and that still does.
    if (SD_BLOCK_DEVICE_ERROR_NONE == status) {
        (void)stop_open_read(sd_card_p, true);
        if (sd_card_p->spi_if_p->state.open_read) status = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    }
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) {
        sd_release(sd_card_p);
        return status;
    }
    do {
        status = in_sd_read_blocks(sd_card_p, buffer, data_address, num_rd_blks);
        if (SD_BLOCK_DEVICE_ERROR_NONE == status) break;
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): CMD12 only if the card may be sending. Read
        // again after data that came wrong (a bad CRC, a data error token), and after anything else
        // if the card was in a read and took the stop.
        const bool open = sd_card_p->spi_if_p->state.open_read;
        const block_dev_err_t stopped = stop_open_read(sd_card_p, false);
        if (sd_card_p->spi_if_p->state.open_read) break;
        if (SD_BLOCK_DEVICE_ERROR_CRC != status && SD_BLOCK_DEVICE_ERROR_READ != status &&
            !(open && SD_BLOCK_DEVICE_ERROR_NONE == stopped))
            break;
    } while (--retries);
    sd_release(sd_card_p);
    return status;
}

/**
 * @brief Send the numbers of the well written (without errors) blocks.
 * 
 * This function sends the ACMD22 command to the SD card to get the number of
 * blocks that were successfully written without errors. It then reads the
 * response from the SD card and returns it.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @param num_p Pointer to a variable to store the number of blocks.
 *
 * @return Block device error code. Returns SD_BLOCK_DEVICE_ERROR_NONE on success,
 *         SD_BLOCK_DEVICE_ERROR_NO_DEVICE if the SD card is not responding,
 *         SD_BLOCK_DEVICE_ERROR_CRC if there was a CRC error reading the response,
 *         SD_BLOCK_DEVICE_ERROR_PARAMETER if an invalid parameter was passed.
 */
static block_dev_err_t get_num_wr_blocks(sd_card_t *sd_card_p, uint32_t *num_p) {
    // Send the ACMD22 command to get the number of written blocks
    block_dev_err_t err = sd_cmd(sd_card_p, ACMD22_SEND_NUM_WR_BLOCKS, 0, true, NULL);
    
    // If the command was not successful, return the error code
    if (SD_BLOCK_DEVICE_ERROR_NONE != err) {
        DBG_PRINTF("Didn't get a response from the disk\n");
        return err;
    }
    
    // Read the response from the SD card and store it in the num_p variable
    err = read_answer(sd_card_p, (uint8_t *)num_p, sizeof(uint32_t));
    *num_p = __builtin_bswap32(*num_p);
    
    // If there was an error reading the response, return the error code
    if (SD_BLOCK_DEVICE_ERROR_NONE != err) {
        DBG_PRINTF("Couldn't read NUM_WR_BLOCKS response from disk\n");
        return err;
    }
    
    // Return success
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): `sd fault cut`, test builds only. sd_block_cut_hook()
// is called once a block's DMA has started: true stops that DMA where it is, as a transfer that
// didn't complete is stopped (#1118). sd_block_cut_done() then says whether it was still running,
// before the driver does anything about it. Weak functions: where nothing defines them (every
// release), nothing is called.
bool sd_block_cut_hook(void) __attribute__((weak));
void sd_block_cut_done(bool was_cut) __attribute__((weak));

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): #1118, a block of a write abandoned part way.
//
// After a start token the card takes the next 512 bytes and a CRC16, whatever they are: a stop
// token or a command sent before that is taken as data. Whatever is missing of the block is at
// most this many bytes, with some to spare for the card's data response; to a card that waits for
// a token instead, 0xFF is an idle bus.
#define SD_BLOCK_FILL (512 + 2 + 8)

static void fill_block(sd_card_t *sd_card_p) {
    for (unsigned i = 0; i < SD_BLOCK_FILL; i++) sd_spi_write(sd_card_p, SPI_FILL_CHAR);
}

// The block's DMA didn't complete (spi_transfer_wait_complete() has stopped it). The block is
// brought to its end, byte by byte without the DMA. Its CRC is then wrong, so a card that checks
// it refuses the block; one that keeps it all the same has it written again (send_all_blocks()).
// The error line is what counts it (src/core/countcheck_names.h): it has no other trace.
static void finish_abandoned_block(sd_card_t *sd_card_p) {
    const spi_t *spi_p = sd_card_p->spi_if_p->spi;
    // Short enough for a log line (160).
    EMSG_PRINTF("a block's transfer did not complete, ended for the card to refuse: DMA %s, "
                "from %08lx, left %lu/%lu, ctrl %08lx/%08lx, SPI %lx/%lx\n",
                spi_p->failed.dma_late ? "on" : "done", (unsigned long)spi_p->failed.tx_at,
                (unsigned long)spi_p->failed.tx_left, (unsigned long)spi_p->failed.rx_left,
                (unsigned long)spi_p->failed.tx_ctrl, (unsigned long)spi_p->failed.rx_ctrl,
                (unsigned long)spi_p->failed.sr, (unsigned long)spi_p->failed.ris);
    write_failing(0);
    sd_card_p->spi_if_p->state.block_abandoned = true;
    sd_card_p->spi_if_p->state.block_refused = true;
    fill_block(sd_card_p);
}

// Ends a multi-block write after a block that failed, and says whether the card answers again:
// NO_RESPONSE when it doesn't. The Stop Tran token first; the specification asks for CMD12 after
// an error, and a card that waits for it gets it when the token brought no answer. Nothing more is
// sent to a card that stays busy (stop_wr_tran()).
static block_dev_err_t stop_failed_wr_tran(sd_card_t *sd_card_p) {
    block_dev_err_t err = stop_wr_tran(sd_card_p);
    if (!(err & SD_BLOCK_DEVICE_ERROR_NO_RESPONSE)) return err;
    if (sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt) {
        EMSG_PRINTF("the card stays busy after a failed block\n");
        return err;
    }
    if (sd_wait_ready(sd_card_p, 0)) {
        (void)sd_cmd(sd_card_p, CMD12_STOP_TRANSMISSION, 0, false, NULL);
        err = sd_cmd(sd_card_p, CMD13_SEND_STATUS, 0, false, NULL);
    }
    if (err & SD_BLOCK_DEVICE_ERROR_NO_RESPONSE)
        EMSG_PRINTF("after a failed block the card answers neither a stop token nor CMD12\n");
    else
        EMSG_PRINTF("after a failed block the card answered to CMD12, not to a stop token\n");
    return err;
}

/**
 * @brief Send a single block of data to the SD card.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @param buffer Pointer to the buffer containing the data to be sent.
 * @param token The token to be sent before the data.
 * @param length The length of the data to be sent.
 *
 * @return Block device error code.
 *
 * @details
 * The function sends a single block of data to the SD card. It starts by sending the start block
 * token, then writes the data using the SPI transfer function. While the SPI transfer is ongoing,
 * the function computes the CRC16 checksum of the data if CRC checking is enabled. After the SPI
 * transfer is complete, the function writes the CRC16 checksum to the SD card. Finally, the function
 * checks the response token and returns an error code if the data was not accepted.
 */
static block_dev_err_t send_block(sd_card_t *sd_card_p, const uint8_t *buffer, uint8_t token,
                                     uint32_t length)
{
    uint8_t response;

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
    sd_card_p->spi_if_p->state.block_abandoned = false;
    sd_card_p->spi_if_p->state.block_refused = false;

    /* Indicate start of block - Start Block Token */
    response = sd_spi_write_read(sd_card_p, token);
    if (!response) {
        DBG_PRINTF("Start Block Token not accepted. Response: 0x%x\n", response);
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the block was never sent
        sd_card_p->spi_if_p->state.block_refused = true;
        write_failing(0);
        return SD_BLOCK_DEVICE_ERROR_WRITE;
    }

    // Write the data
    sd_spi_transfer_start(sd_card_p, buffer, NULL, length);

    /* Optimization:
    While the DMA is busy transfering the block data,
    use the some of the wait time to calculate the CRC.
    Typically, DMA transfer of the block data takes about 244 us,
    but the CRC16 calculation takes only about 66 us.
    */

    uint16_t crc = (~0);
    // While DMA transfers the block, compute CRC:
    if (crc_on) {
        // Compute CRC
        crc = crc16((void *)buffer, length);
    }
    uint32_t timeout = calculate_transfer_time_ms(sd_card_p->spi_if_p->spi, length);
    const bool cut = sd_block_cut_hook && sd_block_cut_hook();  // Changed by SOS
    if (cut) timeout = 0;
    bool ok = sd_spi_transfer_wait_complete(sd_card_p, timeout);
    if (cut && sd_block_cut_done) sd_block_cut_done(!ok);
    if (!ok) {  // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
        finish_abandoned_block(sd_card_p);
        return SD_BLOCK_DEVICE_ERROR_WRITE;
    }

    // Write the checksum CRC16
    sd_spi_write(sd_card_p, crc >> 8);
    sd_spi_write(sd_card_p, crc);

    block_dev_err_t rc = SD_BLOCK_DEVICE_ERROR_NONE;

    // Check the response token
    response = sd_spi_read(sd_card_p);

    // Only CRC and general write error are communicated via response token
    if ((response & SPI_DATA_RESPONSE_MASK) != SPI_DATA_ACCEPTED) {
        EMSG_PRINTF("%s: Block Write not accepted. Response token: 0x%x, "
                "status bits: %d%d%d\n",
                sd_get_drive_prefix(sd_card_p),
                response,
                response & 0b1000 ? 1 : 0,
                response & 0b0100 ? 1 : 0,
                response & 0b0010 ? 1 : 0
                );
        /*
         * The meaning of the status bits (bits 3, 2 & 1)
         * is defined as follows:
         *   '010' - Data accepted.
         *   '101' - Data rejected due to a CRC error.
         *   '110' - Data Rejected due to a Write Error
         * In case of any error (CRC or Write Error) during Write Multiple Block operation, the
         * host shall stop the data transmission using CMD12. In case of a Write Error (response
         * '110'), the host may send CMD13 (SEND_STATUS) in order to get the cause of the write
         * problem. ACMD22 can be used to find the number of well written write blocks.
         */

        rc = SD_BLOCK_DEVICE_ERROR_WRITE;
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
        sd_card_p->spi_if_p->state.block_refused = true;
        write_failing(0);
    }
    // Wait while card is busy programming
    if (false == sd_wait_ready(sd_card_p, sd_timeouts.sd_command)) {
        DBG_PRINTF("%s:%d: Card not ready yet\n", __func__, __LINE__);
        write_failing(sd_timeouts.sd_command);  // Changed by SOS
        rc = SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (SD_BLOCK_DEVICE_ERROR_NONE == rc) write_recovered();  // Changed by SOS
    return rc;
}
/**
 * @brief Send all blocks of data, one block at a time.
 * 
 * The function performs the following steps:
 *  - Sends each block of data using the send_block() function
 *  - Checks the status of each send operation and stop if there is an error
 *  - Updates the buffer pointer and data address after each send operation
 *  - Sets the ongoing_mlt_blk_wrt flag to true if all blocks are sent successfully
 *  - Otherwise, stops the ongoing multiblock write and resets the number of
 *    blocks requested
 * 
 * @param sd_card_p Pointer to the SD card object.
 * @param buffer_p Pointer to the array of const uint8_t pointers. Each pointer
 *                 points to the start of the block of data to be written.
 * @param data_address_p Pointer to the address of the first block of data to be
 *                       written.
 * @param num_wrt_blks_p Pointer to the number of blocks to be written.
 * 
 * @return SD_BLOCK_DEVICE_ERROR_NONE if all blocks are sent successfully,
 *         otherwise an error code.
 */
static block_dev_err_t send_all_blocks(sd_card_t *sd_card_p, const uint8_t *buffer_p[],
        uint32_t * const data_address_p,
        uint32_t * const num_wrt_blks_p)
{
    block_dev_err_t status;
    do {
        status = send_block(sd_card_p, *buffer_p, SPI_START_BLK_MUL_WRITE, sd_block_size);
        if (SD_BLOCK_DEVICE_ERROR_NONE != status) break;
        *buffer_p += sd_block_size;
        ++*data_address_p;
    } while (--*num_wrt_blks_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE == status) {
        myASSERT(!*num_wrt_blks_p);
        sd_card_p->spi_if_p->state.cont_sector_wrt = *data_address_p;
        sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt = true;
    } else {
        // sd_card_p->spi_if_p->state.n_wrt_blks_reqd cleared in stop_wr_tran
        uint32_t n_wrt_blks_reqd = sd_card_p->spi_if_p->state.n_wrt_blks_reqd;
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a card that doesn't answer any more gets no
        // retry.
        const block_dev_err_t stopped = stop_failed_wr_tran(sd_card_p);
        // If the write has ended, nobody can ask about it again: maybe an earlier call's blocks.
        if (stopped & SD_BLOCK_DEVICE_ERROR_NO_RESPONSE) {
            if (!sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt)
                sd_card_p->spi_if_p->state.lost_write = stopped;
            return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
        }
        uint32_t nw;
        block_dev_err_t err = get_num_wr_blocks(sd_card_p, &nw);
        if (SD_BLOCK_DEVICE_ERROR_NONE == err) {
            DBG_PRINTF("blocks_requested: %lu, NUM_WR_BLOCKS: %lu\n",
                    n_wrt_blks_reqd, nw);
            // Changed by SOS (lib/sdcard/SOS-CHANGES.md): go on from where the card
            // stopped. `sent` is how many blocks of this CMD25 the driver saw accepted; the card
            // says it kept `nw`. Blocks it kept past `sent` are skipped (buffer and address move
            // on with them). A count below `sent`, or past the request, ends the retries: the
            // write fails.
            // An abandoned block that the card kept isn't what was to be written: not skipped.
            const uint32_t sent = n_wrt_blks_reqd - *num_wrt_blks_p;
            if (sd_card_p->spi_if_p->state.block_abandoned && nw > sent) nw = sent;
            if (nw >= sent && nw - sent <= *num_wrt_blks_p) {
                *buffer_p += (nw - sent) * sd_block_size;
                *data_address_p += nw - sent;
                *num_wrt_blks_p = n_wrt_blks_reqd - nw;
            } else {
                *num_wrt_blks_p = 0;
                sd_card_p->spi_if_p->state.lost_write = status;     // maybe an earlier call's
            }
        } else if (SD_BLOCK_DEVICE_ERROR_NONE != stopped) {
            // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the card's status has an error, for
            // blocks it had taken, and its count that would say which is missing: no retry.
            *num_wrt_blks_p = 0;
            sd_card_p->spi_if_p->state.lost_write = status;
        }
    }
    return status;
}
// Changed by SOS (lib/sdcard/SOS-CHANGES.md): ACMD23 (SET_WR_BLK_ERASE_COUNT), sent before a CMD25
// that begins a transfer when the caller set `pre_erase_blocks`. It is a hint: a card that
// answers it with an error (illegal command) still gets the write, and the write is what fails or
// not. The argument is 23 bits (SD_PRE_ERASE_MAX, sd_erase.h). `done` is how many blocks of this
// write an earlier try already got to the card (a retry after a failed block, which begins a new
// CMD25 at the rest): the count is the hint less those, so it names the blocks still to come; a
// hint already used up sends nothing.
static block_dev_err_t pre_erase_send(sd_card_t *sd_card_p, uint32_t done) {
    uint32_t n = sd_card_p->pre_erase_blocks;
    if (!n || n <= done) return SD_BLOCK_DEVICE_ERROR_NONE;
    n -= done;
    if (n > SD_PRE_ERASE_MAX) n = SD_PRE_ERASE_MAX;
    return sd_cmd(sd_card_p, ACMD23_SET_WR_BLK_ERASE_COUNT, n, true, NULL);
}
/**
 * @brief Write multiple blocks of data to the SD card.
 * 
 * If there is an ongoing multiblock write and the next write is contiguous,
 * this function will continue the write operation without stopping the
 * transmission. Otherwise, it will stop any ongoing write transmission
 * and send the command to perform the write operation.
 * 
 * @param sd_card_p Pointer to the SD card object.
 * @param buffer_p Pointer to the array of const uint8_t pointers. Each pointer
 *                 points to the data buffer for a block.
 * @param data_address_p Pointer to the integer storing the data address.
 * @param num_wrt_blks_p Pointer to the integer storing the number of blocks to
 *                       write.
 * @return block_dev_err_t Error code indicating the status of the write operation.
 */
static block_dev_err_t in_sd_write_blocks(sd_card_t *sd_card_p, 
                                          const uint8_t *buffer_p[],
                                          uint32_t * const data_address_p,
                                          uint32_t * const num_wrt_blks_p,
                                          const uint32_t done_blks)
{
    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NONE;

    /* Continue a multiblock write */
    if (sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt &&
        	sd_card_p->spi_if_p->state.cont_sector_wrt == *data_address_p) {
        // Update the number of blocks requested for write
        sd_card_p->spi_if_p->state.n_wrt_blks_reqd += *num_wrt_blks_p;
        // Send all blocks of data
        return send_all_blocks(sd_card_p, buffer_p, data_address_p, num_wrt_blks_p);
    }

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): any other ongoing write transmission was stopped
    // by sd_write_blocks(), once.

    (void)pre_erase_send(sd_card_p, done_blks);  // Changed by SOS (lib/sdcard/SOS-CHANGES.md)

    // Send command to perform write operation
    status = sd_cmd(sd_card_p, CMD25_WRITE_MULTIPLE_BLOCK, *data_address_p, false, 0);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;

    // Update the number of blocks requested for write
    sd_card_p->spi_if_p->state.n_wrt_blks_reqd = *num_wrt_blks_p;
    // Send all blocks of data
    return send_all_blocks(sd_card_p, buffer_p, data_address_p, num_wrt_blks_p);
    /* Optimization:
    To optimize large contiguous writes,
    postpone stopping transmission until it is
    clear that the next operation is not a continuation.

    Any transactions other than a `sd_write_blocks`
    continuation must stop any ongoing transmission
    before proceeding.
    */
}
static block_dev_err_t stop_wr_tran(sd_card_t *sd_card_p) {
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a busy card doesn't see the token, and would be
    // left inside the write. It is still owed one: the write stays marked as going on, at an
    // address that no other write continues, and the next call stops it. Those calls wait only
    // SD_OWED_STOP_MS: SOS makes several of them in one pass of core 0's loop.
    const bool owed = SD_STOP_OWED == sd_card_p->spi_if_p->state.cont_sector_wrt;
    if (!sd_wait_ready(sd_card_p, owed ? SD_OWED_STOP_MS : sd_timeouts.sd_command)) {
        sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt = true;
        sd_card_p->spi_if_p->state.cont_sector_wrt = SD_STOP_OWED;
        return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    }
    sd_card_p->spi_if_p->state.cont_sector_wrt = 0;
    sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt = false;
    /* In a Multiple Block write operation, the stop transmission will be
     * done by sending 'Stop Tran' token instead of 'Start Block' token at
     * the beginning of the next block
     */
    sd_spi_write(sd_card_p, SPI_STOP_TRAN);
    /*
    Once the programming operation is completed, the
    host must check the results of the programming
    using the SEND_STATUS command (CMD13).
    Some errors (e.g. address out of range, write
    protect violation, etc.) are detected during
    programming only. The only validation check
    performed on the data block and communicated to
    the host via the data-response token is CRC.
    */

    if (false == sd_wait_ready(sd_card_p, sd_timeouts.sd_command)) {
        DBG_PRINTF("Card not ready yet\n");
    }

    uint32_t stat = 0;
    sd_card_p->spi_if_p->state.n_wrt_blks_reqd = 0;
    return sd_cmd(sd_card_p, CMD13_SEND_STATUS, 0, false, &stat);
}

/**
 * @brief Writes a single block to the SD card
 *
 * @param[in] sd_card_p Pointer to the SD card
 * @param[in] buffer Buffer of data to write to the block
 * @param[in] address Logical Address of the block to write to (LBA)
 *
 * @return
 * - SD_BLOCK_DEVICE_ERROR_NONE on success
 * - error code on failure
 */
static block_dev_err_t write_block(sd_card_t *sd_card_p, const uint8_t *buffer,
                                          uint32_t const address)
{
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): any ongoing multiple block write transmission was
    // stopped by sd_write_blocks(), once.

    // Send command to perform the write operation
    block_dev_err_t status = sd_cmd(sd_card_p, CMD24_WRITE_BLOCK, address, false, 0);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;

    // Write data
    (void)send_block(sd_card_p, buffer, SPI_START_BLOCK, sd_block_size);

    /*
    Once the programming operation is completed, the
    host must check the results of the programming
    using the SEND_STATUS command (CMD13).
    Some errors (e.g. address out of range, write
    protect violation, etc.) are detected during
    programming only. The only validation check
    performed on the data block and communicated to
    the host via the data-response token is CRC.
    */

    // Send command to get the status of the card
    uint32_t stat = 0;
    status = sd_cmd(sd_card_p, CMD13_SEND_STATUS, 0, false, &stat);

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): the status says nothing of a block the card
    // refused, which was a write that worked. (One it took and was slow with is no failure.)
    if (SD_BLOCK_DEVICE_ERROR_NONE == status && sd_card_p->spi_if_p->state.block_refused)
        return SD_BLOCK_DEVICE_ERROR_WRITE;
    return status;
}
/**
 * @brief Programs blocks to a block device
 *
 * @param[in] sd_card_p Pointer to the SD card
 * @param[in] buffer Buffer of data to write to blocks
 * @param[in] data_address Logical Address of block to begin writing to (LBA)
 * @param[in] num_wrt_blks Size to write in blocks
 *
 * @return
 * - SD_BLOCK_DEVICE_ERROR_NONE on success
 * - SD_BLOCK_DEVICE_ERROR_NO_DEVICE if the device (SD card) is missing or not connected
 * - SD_BLOCK_DEVICE_ERROR_CRC if there was a CRC error
 * - SD_BLOCK_DEVICE_ERROR_PARAMETER if an invalid parameter was passed
 * - SD_BLOCK_DEVICE_ERROR_UNSUPPORTED if the command is unsupported
 * - SD_BLOCK_DEVICE_ERROR_NO_INIT if the device is not initialized
 * - SD_BLOCK_DEVICE_ERROR_WRITE if there was an SPI write error
 * - SD_BLOCK_DEVICE_ERROR_ERASE if there was an erase error
 */
static block_dev_err_t sd_write_blocks(sd_card_t *sd_card_p, uint8_t const buffer[],
                                       uint32_t data_address, uint32_t num_wrt_blks) 
{
        TRACE_PRINTF("%s(0x%p, 0x%lx, 0x%lx)\n", __func__, buffer, data_address, num_wrt_blks);
    // Check if the SD card pointer is valid
    if (NULL == sd_card_p)
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;

    // Check if the device is initialized and not missing
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;

    // Check if the number of blocks to write is valid
    if (!num_wrt_blks) return SD_BLOCK_DEVICE_ERROR_PARAMETER;

    // Calculate the end address
    uint32_t end_address = data_address + num_wrt_blks;

    // Check if the end address is within the device's boundaries
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): `>`, as the read's check: the last sector too.
    if (end_address > sd_card_p->state.sectors)
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;

    // Acquire the SD card
    sd_acquire(sd_card_p);

    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NONE;

    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): an open write that this one doesn't go on with is
    // stopped here, once and before any try. If the card failed blocks of that one, or of any write
    // reported as done since it was started, nothing is written: the caller may take the error for
    // this write's and try again, and that must not hide the one that was lost.
    write_time_start();
    if (sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt &&
        (1 == num_wrt_blks || sd_card_p->spi_if_p->state.cont_sector_wrt != data_address))
        status = stop_open_write(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE == status) status = sd_card_p->spi_if_p->state.lost_write;

    // If writing only one block, use the optimized function
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) {
        // the open write failed, or one before it: this one isn't begun
    } else if (1 == num_wrt_blks) {
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): sent again if the card refused it, and only
        // then.
        unsigned retries = sd_timeouts.sd_command_retries;
        do {
            status = write_block(sd_card_p, buffer, data_address);
        } while (SD_BLOCK_DEVICE_ERROR_WRITE == status &&
                 sd_card_p->spi_if_p->state.block_refused && --retries && !write_late());
    } else {
        // If writing multiple blocks, retry the operation until it succeeds or reaches the maximum number of retries
        unsigned retries = sd_timeouts.sd_command_retries;
        const uint32_t requested = num_wrt_blks;
        do {
            if (retries < sd_timeouts.sd_command_retries) DBG_PRINTF("Retrying\n");
            status = in_sd_write_blocks(sd_card_p, &buffer, &data_address, &num_wrt_blks,
                                        requested - num_wrt_blks);
            if (SD_BLOCK_DEVICE_ERROR_WRITE == status)
                DBG_PRINTF("%s status=0x%x data_address=%lu num_wrt_blks=%lu\n", sd_get_drive_prefix(sd_card_p), status, data_address, num_wrt_blks);
        } while (SD_BLOCK_DEVICE_ERROR_WRITE == status && --retries && num_wrt_blks &&
                 !write_late());
    }
    write_time_end();

    // Release the SD card
    sd_release(sd_card_p);

    return status;
}

/**
 * @brief Synchronize the SD card
 *
 * This function is used to ensure that any ongoing write operations are
 * completed before the SD card is released. This is necessary to ensure
 * that the SD card is not released while it is still busy with a write
 * operation.
 *
 * @param sd_card_p Pointer to the SD card object.
 *
 * @return
 * - SD_BLOCK_DEVICE_ERROR_NONE on success
 * - SD_BLOCK_DEVICE_ERROR_WRITE if there was a write error
 * - SD_BLOCK_DEVICE_ERROR_UNSUPPORTED if the command is unsupported
 * - SD_BLOCK_DEVICE_ERROR_NO_INIT if the device is not initialized
 * - SD_BLOCK_DEVICE_ERROR_NO_DEVICE if the device (SD card) is missing or not connected
 */
static block_dev_err_t sd_sync(sd_card_t *sd_card_p) {
    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NONE;
    sd_acquire(sd_card_p);
    // Stop any ongoing transmission
    status = stop_open_write(sd_card_p);
    // Changed by SOS (lib/sdcard/SOS-CHANGES.md): of that write, or of one that another call stopped
    if (SD_BLOCK_DEVICE_ERROR_NONE == status) status = sd_card_p->spi_if_p->state.lost_write;
    sd_release(sd_card_p);
    return status;
}

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): the erase of a range of sectors (CMD32, CMD33,
// CMD38), for `sd trim`. Everything from here to the next marker is SOS's.

// Called about every 100 ms while the driver waits for an erase: SOS adds to core 1's heartbeat
// there. A weak function: where nothing defines it, nothing is called.
void sd_erase_busy_hook(void) __attribute__((weak));

// Bits `hi` down to `lo` of the SD Status register, which the card sends most significant byte
// first: bit 511 is the first byte's top bit.
static uint32_t ssr_bits(const uint8_t ssr[64], unsigned hi, unsigned lo) {
    uint32_t v = 0;
    for (unsigned b = hi + 1; b-- > lo;)
        v = (v << 1) | (((unsigned)ssr[(511 - b) / 8] >> (b % 8)) & 1u);
    return v;
}

// The SD Status's erase fields (SD Physical Layer Simplified Specification, SD Status
// Register): AU_SIZE [431:428], ERASE_SIZE [423:408], ERASE_TIMEOUT [407:402], ERASE_OFFSET
// [401:400], and, from version 5.0, DISCARD_SUPPORT [313] and FULE_SUPPORT [312]: what the card
// advertises, which an SD-mode driver may use; the SPI driver sends neither (sd_erase_blocks()).
static void ssr_parse(const uint8_t ssr[64], sd_erase_info_t *info) {
    // AU_SIZE's codes 1 to 15: 16 KB, then doubling to 8 MB, 12 MB, 16 MB, 24 MB, 32 MB, 64 MB.
    static const uint32_t au_sectors[16] = {0,     32,    64,    128,   256,   512,
                                            1024,  2048,  4096,  8192,  16384, 24576,
                                            32768, 49152, 65536, 131072};
    info->au_sectors = au_sectors[ssr_bits(ssr, 431, 428)];
    info->erase_size = ssr_bits(ssr, 423, 408);
    info->erase_timeout = ssr_bits(ssr, 407, 402);
    info->erase_offset = ssr_bits(ssr, 401, 400);
    info->discard_support = ssr_bits(ssr, 313, 313) != 0;
    info->fule_support = ssr_bits(ssr, 312, 312) != 0;
    info->ssr_ok = true;
}

static bool sd_erase_info_get(sd_card_t *sd_card_p, sd_erase_info_t *info) {
    memset(info, 0, sizeof(*info));
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return false;
    // The CSD's command classes [95:84]: class 5 is erase.
    const uint8_t *csd = sd_card_p->state.CSD;
    uint32_t ccc = ((uint32_t)csd[4] << 4) | (csd[5] >> 4);
    info->erase_class = (ccc & (1u << 5)) != 0;
    sd_acquire(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE != stop_open_write(sd_card_p)) {
        sd_release(sd_card_p);
        return info->erase_class;           // as when the card doesn't give its SD Status
    }
    // ACMD13: an R2 answer (sd_cmd reads its second byte, as for CMD13), then a 64-byte block.
    uint8_t ssr[64];
    block_dev_err_t err = sd_cmd(sd_card_p, ACMD13_SD_STATUS, 0, true, NULL);
    if (SD_BLOCK_DEVICE_ERROR_NONE == err)
        err = read_answer(sd_card_p, ssr, sizeof(ssr));
    sd_release(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE == err)
        ssr_parse(ssr, info);
    return info->erase_class;
}

// The longest wait for an erase of `count` sectors, in ms: the card's own timing when it gave
// it (the SD Status's ERASE_OFFSET plus ERASE_TIMEOUT for each ERASE_SIZE allocation units, one
// unit more for a range that doesn't start on one), twice over and a second more; else
// SD_ERASE_FALLBACK_MS.
static uint32_t erase_timeout_ms(const sd_erase_info_t *info, uint32_t count) {
    if (!info || !info->ssr_ok || !info->au_sectors || !info->erase_size || !info->erase_timeout)
        return SD_ERASE_FALLBACK_MS;
    uint64_t aus = ((uint64_t)count + info->au_sectors - 1) / info->au_sectors + 1;
    uint64_t units = (aus + info->erase_size - 1) / info->erase_size;
    uint64_t ms = (2 * (info->erase_offset + units * info->erase_timeout) + 1) * 1000;
    if (ms < 3000) ms = 3000;
    if (ms > 4ull * SD_ERASE_FALLBACK_MS) ms = 4ull * SD_ERASE_FALLBACK_MS;
    return (uint32_t)ms;
}

// The card holds DO low while it erases: wait for it to release the line, up to `timeout` ms.
static bool erase_wait(sd_card_t *sd_card_p, uint32_t timeout) {
    uint32_t start = millis(), beat = start;
    for (;;) {
        // Two bytes of 0xFF in a row, as sd_wait_ready()'s margin asks.
        if (sd_spi_write_read(sd_card_p, 0xFF) == 0xFF && sd_spi_write_read(sd_card_p, 0xFF) == 0xFF)
            return true;
        uint32_t now = millis();
        if (now - start >= timeout)
            return false;                   // (no DBG_PRINTF: COUNTCHECK_SD_DBG_PRINTF_CALLS)
        if (now - beat >= 100) {
            beat = now;
            if (sd_erase_busy_hook) sd_erase_busy_hook();
        }
    }
}

// One erase (CMD38 with argument 0, the only kind sent here: the SD specification (v6.00,
// 4.3.5.2) says DISCARD, argument 1, isn't supported through the SPI interface, and a card may
// then do nothing; sd_erase_blocks() refuses the other kinds).
//
// A card still holding DO low after its own timing is not given up on at once: sending it
// anything, CMD0 above all, while it erases may corrupt it. The wait goes on for
// SD_ERASE_BUSY_LIMIT_MS (the heartbeat fed); a card that comes ready then finished late
// (SD_BLOCK_DEVICE_ERROR_ERASE_LATE: fine itself, but the caller should stop erasing), one that
// doesn't is SD_BLOCK_DEVICE_ERROR_ERASE_BUSY and must not be sent a command, CMD0 least of all,
// before it is powered off.
static block_dev_err_t erase_once(sd_card_t *sd_card_p, uint32_t first, uint32_t count,
                                  uint32_t timeout) {
    // SDHC and SDXC take block addresses, and the driver starts no other card (init refuses an
    // SDSC), so the sector numbers are the arguments.
    block_dev_err_t status = sd_cmd(sd_card_p, CMD32_ERASE_WR_BLK_START_ADDR, first, false, NULL);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;
    status = sd_cmd(sd_card_p, CMD33_ERASE_WR_BLK_END_ADDR, first + count - 1, false, NULL);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;
    // CMD38 answers R1b: sd_cmd waits sd_timeouts.sd_command for the busy to end, which an
    // erase can outlast; the wait goes on here for the card's own time.
    status = sd_cmd(sd_card_p, CMD38_ERASE, 0, false, NULL);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status) return status;
    if (!erase_wait(sd_card_p, timeout)) {
        if (!erase_wait(sd_card_p, SD_ERASE_BUSY_LIMIT_MS)) return SD_BLOCK_DEVICE_ERROR_ERASE_BUSY;
        return SD_BLOCK_DEVICE_ERROR_ERASE_LATE;
    }
    // The status says whether the erase went through (erase parameter, reset, write protection).
    return sd_cmd(sd_card_p, CMD13_SEND_STATUS, 0, false, NULL);
}

static block_dev_err_t sd_erase_blocks(sd_card_t *sd_card_p, uint32_t first, uint32_t count,
                                       const sd_erase_info_t *info, sd_erase_kind_t kind) {
    if (NULL == sd_card_p) return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    // Nothing is sent for a kind SPI mode doesn't have; an SD-mode driver's erase takes them.
    if (SD_ERASE_PLAIN != kind) return SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI;
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    if (!count || first >= sd_card_p->state.sectors ||
        count > sd_card_p->state.sectors - first)
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    if (SDCARD_V2HC != sd_card_p->state.card_type) return SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
    uint32_t timeout = erase_timeout_ms(info, count);
    sd_acquire(sd_card_p);
    block_dev_err_t status = SD_BLOCK_DEVICE_ERROR_NONE;
    // An open multi-block write ends before anything else is sent.
    status = stop_open_write(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE == status)
        status = erase_once(sd_card_p, first, count, timeout);
    sd_release(sd_card_p);
    return status;
}
// End of SOS's erase.

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): a vendor read with CMD56 (GEN_CMD), for `sd health`.
// Everything from here to the next marker is SOS's.

// The card was sent CMD56 and answered, and the data did not come whole: end the data phase and
// leave the card where the next start of it (CMD0 and the rest) will find it. CMD12 first, as a
// failed read's retry does (R1b: sd_cmd() waits for the busy to end). A card that still holds DO
// after it is taken off the bus (CS high, 80 clocks, as at power-up) and asked again; one that
// still holds it is reset with CMD0 and marked not initialized, so that the next mount starts it
// afresh (the driver's init returns early for a card it thinks is up). Sends no more than a few
// commands and takes no memory: fine on core 1. A card that waits for the data of a write is
// not helped by any of it (it is not written to): it needs to be taken out and put in.
static void sd_vendor_recover(sd_card_t *sd_card_p) {
    (void)sd_cmd(sd_card_p, CMD12_STOP_TRANSMISSION, 0x0, false, 0);
    if (sd_wait_ready(sd_card_p, 0)) return;
    uint8_t ones[10];
    memset(ones, 0xFF, sizeof ones);
    sd_spi_deselect(sd_card_p);
    spi_transfer(sd_card_p->spi_if_p->spi, ones, NULL, sizeof ones);
    sd_spi_select(sd_card_p);
    if (sd_wait_ready(sd_card_p, 100)) return;
    (void)sd_cmd(sd_card_p, CMD0_GO_IDLE_STATE, 0x0, false, NULL);
    sd_card_p->state.m_Status |= STA_NOINIT;
}

// The last resort (an opt-in of `sd health --unstick`): a card that answered CMD56 with R1 and
// then sent no start token may be waiting for the data of a write, and nothing but that data
// frees it. One block of 0x00 is sent with a CRC16 that is the correct one XOR 0xFFFF, so a card
// that checks CRCs (CMD59 on) answers "data rejected, CRC error" (0x0B) and writes nothing; one
// that takes it (0x05) has written the block. `block` is a 512-byte scratch buffer (SRAM, it is
// overwritten). Not sent at all when the driver doesn't check CRCs (the caller has refused it).
// Then the card's busy is waited for (bounded), and CMD13's R2 is asked. All of it is recorded
// in `u`; nothing is allocated or logged.
static void sd_vendor_unstick(sd_card_t *sd_card_p, uint8_t *block, sd_vendor_unstick_t *u) {
    memset(block, 0x00, 512);
    uint16_t crc = (uint16_t)(crc16(block, 512) ^ 0xFFFFu);
    u->sent = true;
    for (int i = 0; i < 4; i++)
        sd_spi_write(sd_card_p, SPI_FILL_CHAR);
    sd_spi_write(sd_card_p, SPI_START_BLOCK);
    if (sd_spi_transfer(sd_card_p, block, NULL, 512)) {
        sd_spi_write(sd_card_p, (uint8_t)(crc >> 8));
        sd_spi_write(sd_card_p, (uint8_t)crc);
    }
    u->response = SPI_FILL_CHAR;
    for (int i = 0; i < 8 && SPI_FILL_CHAR == u->response; i++)
        u->response = sd_spi_read(sd_card_p);
    u->busy_timeout = !sd_wait_ready(sd_card_p, sd_timeouts.sd_command);
    uint32_t r2 = 0;
    // Only an R2 counts: sd_cmd() ends early, with R1 alone, for no answer, a CRC error or
    // illegal command.
    block_dev_err_t err = sd_cmd(sd_card_p, CMD13_SEND_STATUS, 0, false, &r2);
    u->r2_valid = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE != err && SD_BLOCK_DEVICE_ERROR_CRC != err &&
                  SD_BLOCK_DEVICE_ERROR_UNSUPPORTED != err;
    if (u->r2_valid) u->r2 = r2;
}

// One 512-byte block from CMD56 with argument `arg`, read as CMD17's is (R1, the start token,
// the data, its CRC16 when the driver checks them). CMD56's bit 0 is its direction: 1 reads, 0
// writes a block to the card, where a vendor's own command may change the card. Only reads are
// sent: an `arg` with bit 0 clear is refused with SD_BLOCK_DEVICE_ERROR_REFUSED before
// anything is sent (no command, not a byte clocked); so is a card that isn't initialized. Any
// other error, PARAMETER included (a failed stop of a write, an R1 address error), is the
// card's, after something was sent. `*r1`, when given, is the card's R1 byte
// (0xFF when it gave none). Over SPI a card that doesn't have the command answers illegal
// command (SD_BLOCK_DEVICE_ERROR_UNSUPPORTED), or nothing (_NO_RESPONSE): the card is as it was.
// After the answer was taken and the data didn't come whole (no start token, a bad CRC) the
// card is brought out of the data phase (sd_vendor_recover()), so that it isn't left sending.
// `unstick`, when not NULL, asks for more after a missing start token (sd_vendor_unstick() sends a
// block): it is refused (_REFUSED, nothing sent) when the card doesn't check CRCs, since the
// block's wrong CRC would then not be noticed and the block written (the card must have accepted
// CMD59 at its init, not only the driver want it: crc_on && crc_card_on). After that block the card
// is ended as above, then sent CMD0 (up to 3 times, until it answers idle), and marked not
// initialized: what `unstick` says is the card's own (data response, R2, the CMD0's R1).
static block_dev_err_t sd_read_vendor(sd_card_t *sd_card_p, uint32_t arg, uint8_t *buffer,
                                      uint32_t *r1, sd_vendor_unstick_t *unstick) {
    if (r1) *r1 = 0xFF;
    if (unstick) memset(unstick, 0, sizeof *unstick);
    if (!(arg & 1u)) return SD_BLOCK_DEVICE_ERROR_REFUSED;
    if (sd_card_p->state.m_Status & (STA_NOINIT | STA_NODISK))
        return SD_BLOCK_DEVICE_ERROR_REFUSED;
    if (unstick && !(crc_on && crc_card_on)) {
        unstick->refused_no_crc = true;
        return SD_BLOCK_DEVICE_ERROR_REFUSED;
    }
    sd_acquire(sd_card_p);
    // Stop any ongoing write transmission, as every other command does first.
    block_dev_err_t status = stop_open_write(sd_card_p);
    uint32_t resp = 0xFF;
    if (SD_BLOCK_DEVICE_ERROR_NONE == status)
        status = sd_cmd(sd_card_p, CMD56_GEN_CMD, arg, false, &resp);
    if (r1) *r1 = resp;
    if (SD_BLOCK_DEVICE_ERROR_NONE == status) {
        status = read_bytes(sd_card_p, buffer, 512);
        if (SD_BLOCK_DEVICE_ERROR_NONE != status) {
            bool no_token = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE == status;
            if (unstick && no_token)
                sd_vendor_unstick(sd_card_p, buffer, unstick);
            sd_vendor_recover(sd_card_p);
            if (unstick && unstick->sent) {
                unstick->cmd0_tried = true;
                unstick->cmd0_r1 = 0xFF;
                for (int i = 0; i < 3 && R1_IDLE_STATE != unstick->cmd0_r1; i++) {
                    uint32_t r = 0xFF;
                    (void)sd_cmd(sd_card_p, CMD0_GO_IDLE_STATE, 0x0, false, &r);
                    unstick->cmd0_r1 = r;
                }
                sd_card_p->state.m_Status |= STA_NOINIT;
            }
        }
    }
    sd_release(sd_card_p);
    return status;
}
// End of SOS's vendor read.

/*!< Number of retries for sending CMDO */
#define SD_CMD0_GO_IDLE_STATE_RETRIES 10

/**
 * @brief Resets the SD card to the idle state.
 *
 * This function sends the initializing sequence to the SD card and waits for it to enter the idle state.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @return The response from the SD card.
 * @retval R1_IDLE_STATE if the SD card successfully entered the idle state.
 * @retval R1_NO_RESPONSE if the SD card did not respond.
 */
static uint32_t in_sd_go_idle_state(sd_card_t *sd_card_p) {
    /*
     Power ON or card insertion
     After supply voltage reached above 2.2 volts,
     wait for one millisecond at least.
     Set SPI clock rate between 100 kHz and 400 kHz.
     Set DI and CS high and apply 74 or more clock pulses to SCLK.
     The card will enter its native operating mode and go ready to accept native
     command.
     */
    sd_spi_go_low_frequency(sd_card_p);
    crc_card_on = false;  // Changed by SOS: a reset card has its CRC check off
    sd_card_p->spi_if_p->state.ongoing_mlt_blk_wrt = false;  // Changed by SOS: nor a write open
    sd_card_p->spi_if_p->state.open_read = false;            // nor a read
    sd_card_p->spi_if_p->state.lost_write = SD_BLOCK_DEVICE_ERROR_NONE;     // nor an error to tell
    sd_card_p->spi_if_p->state.cont_sector_wrt = 0;

    uint32_t response = R1_NO_RESPONSE;

    /* Resetting the MCU SPI master may not reset the on-board SDCard, in which
     * case when MCU power-on occurs the SDCard will resume operations as
     * though there was no reset. In this scenario the first CMD0 will
     * not be interpreted as a command and get lost. For some cards retrying
     * the command overcomes this situation. */
    for (int i = 0; i < SD_CMD0_GO_IDLE_STATE_RETRIES; i++) {
        /*
         After power up, the host starts the clock and sends the initializing sequence on the CMD line.
         This sequence is a contiguous stream of logical ‘1’s. The sequence length is the maximum of 1msec,
         74 clocks or the supply-ramp-uptime; the additional 10 clocks
         (over the 64 clocks after what the card should be ready for communication) is
         provided to eliminate power-up synchronization problems.
         */
        // Set DI and CS high and apply 74 or more clock pulses to SCLK:
        sd_spi_deselect(sd_card_p);
        uint8_t ones[10];
        memset(ones, 0xFF, sizeof ones);
        uint32_t start = millis();
        do {
            spi_transfer(sd_card_p->spi_if_p->spi, ones, NULL, sizeof ones);
        } while (millis() - start < 1);
        sd_spi_select(sd_card_p);

        sd_cmd(sd_card_p, CMD0_GO_IDLE_STATE, 0x0, false, &response);
        if (R1_IDLE_STATE == response) {
            break;
        }
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): #1118. The board may have reset inside a
        // write, and the card, which kept its power, takes CMD0 as data or passes it over. Its
        // block is brought to an end and the write stopped: CMD12 after the first try, the Stop
        // Tran token after the second. About 11 ms at 400 kHz, once, when there is no card.
        if (0 == i) {
            fill_block(sd_card_p);
            sd_wait_ready(sd_card_p, 100);
            (void)sd_cmd_spi(sd_card_p, CMD12_STOP_TRANSMISSION, 0);
        } else if (1 == i) {
            sd_spi_write(sd_card_p, SPI_STOP_TRAN);
        }
        if (i < 2) sd_wait_ready(sd_card_p, 100);
        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): a card that answered, but not idle, is busy
        // or in a transfer, not absent: it is given time to let go of DO before the next try.
        if (R1_NO_RESPONSE != response && i + 1 < SD_CMD0_GO_IDLE_STATE_RETRIES)
            sd_wait_ready(sd_card_p, 100);
    }
    return response;
}
/**
 * @brief Resets the SD card to the idle state.
 *
 * This function sends the initializing sequence to the SD card and waits for it to enter the idle state.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @return The response from the SD card.
 * @retval R1_IDLE_STATE if the SD card successfully entered the idle state.
 * @retval R1_NO_RESPONSE if the SD card did not respond.
 */
uint32_t sd_go_idle_state(sd_card_t *sd_card_p) {
    sd_spi_lock(sd_card_p);
    uint32_t response = in_sd_go_idle_state(sd_card_p);
    sd_spi_release(sd_card_p);
    return response;
}
/**
 * @brief Initializes the SD card medium.
 *
 * This function initializes the SD card medium by following the SD card initialization sequence.
 * It transitions the card from SD card mode to SPI mode by sending the CMD0 command and applying
 * the initializing sequence. It then sends the CMD8 command to check if the card supports the
 * SD version 2.0 specification. If the card rejects the command, it assumes the card is using the
 * legacy protocol or is a MMC card. It then enables or disables CRC based on the crc_on flag.
 * It reads the OCR (Operating Conditions Register) using the CMD58 command and checks if the card
 * supports the voltage range of 3.3V. If not, it sets the card type to CARD_UNKNOWN and returns
 * SD_BLOCK_DEVICE_ERROR_UNUSABLE. It sets the card type based on the response of the ACMD41 command.
 * If the initialization is successful, it disables or enables CRC and sets the card type based on
 * the response of the CMD58 command. It then disconnects the 50 KOhm pull-up resistor on CS (pin 1)
 * of the card using the ACMD42_SET_CLR_CARD_DETECT command.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @return The block device error status.
 * @retval SD_BLOCK_DEVICE_ERROR_NONE if the initialization is successful.
 * @retval SD_BLOCK_DEVICE_ERROR_NO_DEVICE if the card did not respond.
 * @retval SD_BLOCK_DEVICE_ERROR_UNUSABLE if the card does not support the voltage range.
 */
static block_dev_err_t sd_init_medium(sd_card_t *sd_card_p) {
    int32_t status = SD_BLOCK_DEVICE_ERROR_NONE;
    uint32_t response, arg;

    // The card is transitioned from SDCard mode to SPI mode by sending the CMD0
    // + CS Asserted("0")
    if (in_sd_go_idle_state(sd_card_p) != R1_IDLE_STATE) {
        EMSG_PRINTF("No disk, or could not put SD card in to SPI idle state\n");
        return SD_BLOCK_DEVICE_ERROR_NO_DEVICE;
    }

    // Send CMD8, if the card rejects the command then it's probably using the
    // legacy protocol, or is a MMC, or just flat-out broken
    status = sd_cmd8(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE != status && SD_BLOCK_DEVICE_ERROR_UNSUPPORTED != status) {
        return status;
    }

    if (crc_on) {
        size_t retries = 3;
        do {
            // Enable CRC
            status = sd_cmd(sd_card_p, CMD59_CRC_ON_OFF, 1, false, 0);
        } while (--retries && (SD_BLOCK_DEVICE_ERROR_NONE != status));
        crc_card_on = SD_BLOCK_DEVICE_ERROR_NONE == status;  // Changed by SOS
    }

    // Read OCR - CMD58 Response contains OCR register
    if (SD_BLOCK_DEVICE_ERROR_NONE !=
        (status = sd_cmd(sd_card_p, CMD58_READ_OCR, 0x0, false, &response))) {
        return status;
    }
    // Check if card supports voltage range: 3.3V
    if (!(response & OCR_3_3V)) {
        sd_card_p->state.card_type = CARD_UNKNOWN;
        status = SD_BLOCK_DEVICE_ERROR_UNUSABLE;
        return status;
    }

    // HCS is set 1 for HC/XC capacity cards for ACMD41, if supported
    arg = 0x0;
    if (SDCARD_V2 == sd_card_p->state.card_type) {
        arg |= OCR_HCS_CCS;
    }
    /* Idle state bit in the R1 response of ACMD41 is used by the card to inform
     * the host if initialization of ACMD41 is completed. "1" indicates that the
     * card is still initializing. "0" indicates completion of initialization.
     * The host repeatedly issues ACMD41 until this bit is set to "0".
     */
    uint32_t start = millis();
    const uint32_t timeout = wait_limit(sd_timeouts.sd_command, 1000);  // Changed by SOS
    do {
        status = sd_cmd(sd_card_p, ACMD41_SD_SEND_OP_COND, arg, true, &response);
    } while (response & R1_IDLE_STATE && millis() - start < timeout);
    // Initialization complete: ACMD41 successful
    if ((SD_BLOCK_DEVICE_ERROR_NONE != status) || (0x00 != response)) {
        sd_card_p->state.card_type = CARD_UNKNOWN;
        EMSG_PRINTF("Timeout waiting for card\n");
        return status;
    }

    if (SDCARD_V2 == sd_card_p->state.card_type) {
        // Get the card capacity CCS: CMD58
        if (SD_BLOCK_DEVICE_ERROR_NONE ==
            (status = sd_cmd(sd_card_p, CMD58_READ_OCR, 0x0, false, &response))) {
            // High Capacity card
            if (response & OCR_HCS_CCS) {
                sd_card_p->state.card_type = SDCARD_V2HC;
                DBG_PRINTF("Card Initialized: High Capacity Card\n");
            } else {
                DBG_PRINTF("Card Initialized: Standard Capacity Card: Version 2.x\n");
            }
        }
    } else {
        sd_card_p->state.card_type = SDCARD_V1;
        DBG_PRINTF("Card Initialized: Version 1.x Card\n");
    }

    if (!crc_on) {
        // Disable CRC
        status = sd_cmd(sd_card_p, CMD59_CRC_ON_OFF, 0, false, 0);
    }

    /* Disconnect the 50 KOhm pull-up resistor on CS (pin 1) of the card.
    The pull-up may be used for card detection.

    At power up this line has a 50KOhm pull up enabled in the card.
    This resistor serves two functions Card detection and Mode Selection.
    For Mode Selection, the host can drive the line high or let it be pulled high to select SD
    mode. If the host wants to select SPI mode it should drive the line low. For Card detection,
    the host detects that the line is pulled high. This pull-up should be disconnected by the
    user, during regular data transfer, with SET_CLR_CARD_DETECT (ACMD42) command. */

    status = sd_cmd(sd_card_p, ACMD42_SET_CLR_CARD_DETECT, 0, true, NULL);

    return status;
}

/**
 * @brief Tests the communication with the SD card.
 *
 * This function is used to test the communication with the SD card. It first checks if the
 * SD card is already initialized, and if so, it sends a command to get the card status. If the
 * card status is not received, it assumes that the card is no longer present and sets the
 * `STA_NOINIT` flag in the card status. If the card is not initialized, it performs a light
 * version of the initialization to test the communication. It sends the initializing sequence
 * and waits for the card to go idle. If the card responds with a response status, it assumes
 * that the communication is successful and returns `true`. If the card does not respond, it
 * assumes that something is holding the DO line and returns `false`.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @return `true` if the communication with the SD card is successful, `false` otherwise.
 */
static bool sd_spi_test_com(sd_card_t *sd_card_p) {
    // This is allowed to be called before initialization, so ensure mutex is created
    if (!mutex_is_initialized(&sd_card_p->state.mutex)) mutex_init(&sd_card_p->state.mutex);

    sd_acquire(sd_card_p);

    bool success = false;

    if (!(sd_card_p->state.m_Status & STA_NOINIT)) {
        // SD card is currently initialized

        // Changed by SOS (lib/sdcard/SOS-CHANGES.md): one that a read left sending is there, and its
        // data would be taken for the answer.
        (void)stop_open_read(sd_card_p, true);
        if (sd_card_p->spi_if_p->state.open_read) {
            sd_release(sd_card_p);
            return true;
        }

        // Timeout of 0 means only check once
        if (sd_wait_ready(sd_card_p, 0)) {
            // DO has been released, try to get status
            uint32_t response;
            for (unsigned i = 0; i < sd_timeouts.sd_command_retries; i++) {
                // Send command over SPI interface
                response = sd_cmd_spi(sd_card_p, CMD13_SEND_STATUS, 0);
                if (R1_NO_RESPONSE != response) {
                    // Got a response!
                    success = true;
                    break;
                }
            }

            if (!success) {
                // Card no longer sensed - ensure card is initialized once re-attached
                sd_card_p->state.m_Status |= STA_NOINIT;
            }
        } else {
            // SD card is currently holding DO which is sufficient enough to know it's still
            // there
            success = true;
        }
    } else {
        // Do a "light" version of init, just enough to test com

        // Initialize the member variables
        sd_card_p->state.card_type = SDCARD_NONE;

        sd_spi_go_low_frequency(sd_card_p);
        sd_spi_send_initializing_sequence(sd_card_p);

        if (sd_wait_ready(sd_card_p, 0)) {
            // DO has been released, try to make SD card go idle
            uint32_t response;
            for (unsigned i = 0; i < sd_timeouts.sd_command_retries; i++) {
                // Send command over SPI interface
                response = sd_cmd_spi(sd_card_p, CMD0_GO_IDLE_STATE, 0);
                if (R1_NO_RESPONSE != response) {
                    // Got a response!
                    success = true;
                    break;
                }
            }
        } else {
            // Something is holding DO - better to return false and allow user to try again
            // later
            success = false;
        }
    }

    sd_release(sd_card_p);

    return success;
}

/**
 * @brief Initializes the SD card over SPI.
 *
 * This function initializes the SD card over SPI. It first checks if the SD card is already
 * initialized, and if so, it returns the current status. If the card is not initialized, it
 * performs the initialization sequence and returns the status of the card. The card is
 * initialized by sending the initializing sequence, checking the card type, setting the SCK
 * for data transfer, and setting the block length to 512. The card is now considered initialized
 * and its status is returned.
 *
 * @param sd_card_p Pointer to the SD card object.
 * @return The status of the SD card:
 *  STA_NOINIT = 0x01, // Drive not initialized 
 *  STA_NODISK = 0x02, // No medium in the drive
 *  STA_PROTECT = 0x04 // Write protected
 */
DSTATUS sd_card_spi_init(sd_card_t *sd_card_p) {
    TRACE_PRINTF("> %s\n", __FUNCTION__);

    // Acquire the lock
    sd_lock(sd_card_p);

    // Check if there's a card in the socket before proceeding
    sd_card_detect(sd_card_p);
    if (sd_card_p->state.m_Status & STA_NODISK) {
        // Release the lock and return the current status
        sd_unlock(sd_card_p);
        return sd_card_p->state.m_Status;
    }
    // Check if we're not already initialized before proceeding
    if (!(sd_card_p->state.m_Status & STA_NOINIT)) {
        // Release the lock and return the current status
        sd_unlock(sd_card_p);
        return sd_card_p->state.m_Status;
    }

    // Initialize the member variables
    sd_card_p->state.card_type = SDCARD_NONE;

    // Acquire the SD card
    sd_spi_acquire(sd_card_p);

    // Initialize the medium
    int err = sd_init_medium(sd_card_p);
    if (SD_BLOCK_DEVICE_ERROR_NONE != err) {
        EMSG_PRINTF("Failed to initialize card\n");
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }
    // No support for SDSC Card (CCS=0) with byte unit address
    if (SDCARD_V2HC != sd_card_p->state.card_type) {
        EMSG_PRINTF("SD Standard Capacity Memory Card unsupported\n");
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }

    DBG_PRINTF("SD card initialized\n");

    // Set SCK for data transfer
    sd_spi_go_high_frequency(sd_card_p);

    // Get the number of sectors on the card
    sd_card_p->state.sectors = in_sd_spi_sectors(sd_card_p);
    if (0 == sd_card_p->state.sectors) {
        // CMD9 failed
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }
    // Get the CID of the card
    if (SD_BLOCK_DEVICE_ERROR_NONE != sd_cmd(sd_card_p, CMD10_SEND_CID, 0x0, false, 0)) {
        DBG_PRINTF("Didn't get a response from the disk\n");
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }
    if (read_answer(sd_card_p, (uint8_t *)&sd_card_p->state.CID, sizeof(CID_t)) != 0) {
        DBG_PRINTF("Couldn't read CID response from disk\n");
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }

    // Set the block length to 512 (CMD16)
    if (SD_BLOCK_DEVICE_ERROR_NONE !=
        sd_cmd(sd_card_p, CMD16_SET_BLOCKLEN, sd_block_size, false, 0)) {
        DBG_PRINTF("Set %u-byte block timed out\n", sd_block_size);
        sd_release(sd_card_p);
        return sd_card_p->state.m_Status;
    }

    // The card is now initialized
    sd_card_p->state.m_Status &= ~STA_NOINIT;

    // Release the SD card
    sd_release(sd_card_p);

    // Return the disk status
    return sd_card_p->state.m_Status;
}

/**
 * @brief Deinitializes the SD card.
 *
 * This function deinitializes the SD card by setting the STA_NOINIT bit in the
 * status field and setting the card type to SDCARD_NONE. It also deinitializes
 * the chip select GPIO.
 *
 * @param sd_card_p Pointer to the sd_card_t structure to be deinitialized.
 */
static void sd_deinit(sd_card_t *sd_card_p) {
    sd_card_p->state.m_Status |= STA_NOINIT;
    sd_card_p->state.card_type = SDCARD_NONE;

    if ((uint)-1 != sd_card_p->spi_if_p->ss_gpio) {
        gpio_deinit(sd_card_p->spi_if_p->ss_gpio);
        gpio_set_dir(sd_card_p->spi_if_p->ss_gpio, GPIO_IN);
    }
}

/**
 * @brief Initializes the sd_card_t structure.
 *
 * This function initializes the sd_card_t structure with pointers to the
 * respective functions for reading and writing blocks, syncing the card,
 * initializing the card, deinitializing the card, getting the number of
 * sectors, and testing the card's communication. It also initializes the chip
 * select GPIO pin.
 *
 * @param sd_card_p Pointer to the sd_card_t structure to be initialized.
 */
void sd_spi_ctor(sd_card_t *sd_card_p) {
    sd_card_p->write_blocks = sd_write_blocks;
    sd_card_p->read_blocks = sd_read_blocks;
    sd_card_p->sync = sd_sync;
    sd_card_p->erase = sd_erase_blocks;         // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
    sd_card_p->erase_info = sd_erase_info_get;
    sd_card_p->read_vendor = sd_read_vendor;    // Changed by SOS (lib/sdcard/SOS-CHANGES.md)
    sd_card_p->init = sd_card_spi_init;
    sd_card_p->deinit = sd_deinit;
    sd_card_p->get_num_sectors = sd_spi_sectors;
    sd_card_p->sd_test_com = sd_spi_test_com;

    // Chip select is active-low, so we'll initialise it to a
    // driven-high state.
    if ((uint)-1 == sd_card_p->spi_if_p->ss_gpio) return;
    gpio_init(sd_card_p->spi_if_p->ss_gpio);
    gpio_put(sd_card_p->spi_if_p->ss_gpio, 1);  // Avoid any glitches when enabling output
    gpio_set_dir(sd_card_p->spi_if_p->ss_gpio, GPIO_OUT);
    gpio_put(sd_card_p->spi_if_p->ss_gpio, 1);  // In case set_dir does anything
    if (sd_card_p->spi_if_p->set_drive_strength) {
        gpio_set_drive_strength(sd_card_p->spi_if_p->ss_gpio,
                                sd_card_p->spi_if_p->ss_gpio_drive_strength);
    }
}

/* [] END OF FILE */
