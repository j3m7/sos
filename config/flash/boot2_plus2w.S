// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2022 Raspberry Pi (Trading) Ltd.
// Changes: Copyright (C) 2026 Julio Martinez
//
// How a Plus 2 W's flash (Winbond W25Q128JV) is read: quad, in continuous read mode, at the system clock over 2
// (docs/design/clocks.md §10). It runs at the start, from RAM, and again after every flash operation, from the
// SDK's copy. This is the Pico SDK's boot_stage2/boot2_w25q080.S for the Arm cores, with two changes:
//   - the chip stays deselected for longer between two reads. The SDK's half SCK clock is 4.6 ns at 218 MHz, and
//     the chip needs 10 (tSHSL1);
//   - status register 2 is written only if its quad enable bit is clear, not if any other bit is set.
//
// The chip's limits, from its data sheet (W25Q128JV-DTR, revision C, 3.0 to 3.6 V), and what it gets here, which is
// the same number of system clocks at any speed:
//                                        limit      150 MHz   218 MHz
//   clock (FR)                           133 MHz    75        109
//   deselected between reads (tSHSL1)    10 ns      20.0      13.8     3 system clocks
//   select to the first clock (tSLCH)    3 ns       6.7       4.6      1
//   last clock to deselect (tCHSH)       3 ns       6.7       4.6      1 at least
//   clock low to data (tCLQV)            6 ns       13.3      9.2      2, RXDELAY's 1 with them; the pads' delay
//                                                                      comes off this
//
// It must not depend on where it is, uses the stack only, and has 252 bytes at most.

#include "pico/asm_helper.S"
#include "hardware/regs/addressmap.h"
#include "hardware/regs/pads_qspi.h"
#include "hardware/regs/qmi.h"

// The system clock over this, up to 109 of the chip's 133 MHz (tests/test_clocks.c).
#define CLKDIV 2
// When a bit is taken, in half system clocks after SCK rises.
#define RXDELAY 2
// System clocks more than half an SCK clock (which is one).
#define MIN_DESELECT 2

#define CMD_READ 0xeb               // fast read, quad I/O
#define MODE_CONTINUOUS_READ 0xa0   // the next read comes without the command
#define WAIT_CYCLES 4

#define CMD_WRITE_ENABLE 0x06
#define CMD_READ_STATUS 0x05
#define CMD_READ_STATUS2 0x35
#define CMD_WRITE_STATUS 0x01
#define SREG_DATA 0x02              // quad enable, in status register 2

// SCLK: 8 mA, no slew limiting, input buffer disabled
#define INIT_PAD_SCLK  (\
    2 << PADS_QSPI_GPIO_QSPI_SCLK_DRIVE_LSB | \
    PADS_QSPI_GPIO_QSPI_SCLK_SLEWFAST_BITS | \
0)

// For the status register: slow, 5 MHz at 150 MHz.
#define INIT_DIRECT_CSR (\
    30 << QMI_DIRECT_CSR_CLKDIV_LSB | \
    QMI_DIRECT_CSR_EN_BITS | \
    QMI_DIRECT_CSR_AUTO_CS0N_BITS | \
0)

#define INIT_M0_TIMING (\
    1            << QMI_M0_TIMING_COOLDOWN_LSB |\
    MIN_DESELECT << QMI_M0_TIMING_MIN_DESELECT_LSB |\
    RXDELAY      << QMI_M0_TIMING_RXDELAY_LSB |\
    CLKDIV       << QMI_M0_TIMING_CLKDIV_LSB |\
0)

#define INIT_M0_RCMD (\
    CMD_READ             << QMI_M0_RCMD_PREFIX_LSB |\
    MODE_CONTINUOUS_READ << QMI_M0_RCMD_SUFFIX_LSB |\
0)

// Set read format (serial command prefix, everything else quad)
// Initial dummy transfer has a serial EBh prefix, and has XIP mode bits
// set after the address. Subsequent transfers don't need the prefix, as long
// as the mode bits are set correctly.
#define INIT_M0_RFMT (\
    QMI_M0_RFMT_PREFIX_WIDTH_VALUE_S << QMI_M0_RFMT_PREFIX_WIDTH_LSB |\
    QMI_M0_RFMT_ADDR_WIDTH_VALUE_Q   << QMI_M0_RFMT_ADDR_WIDTH_LSB |\
    QMI_M0_RFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M0_RFMT_SUFFIX_WIDTH_LSB |\
    QMI_M0_RFMT_DUMMY_WIDTH_VALUE_Q  << QMI_M0_RFMT_DUMMY_WIDTH_LSB |\
    QMI_M0_RFMT_DATA_WIDTH_VALUE_Q   << QMI_M0_RFMT_DATA_WIDTH_LSB |\
    QMI_M0_RFMT_PREFIX_LEN_VALUE_8   << QMI_M0_RFMT_PREFIX_LEN_LSB |\
    QMI_M0_RFMT_SUFFIX_LEN_VALUE_8   << QMI_M0_RFMT_SUFFIX_LEN_LSB |\
    WAIT_CYCLES                      << QMI_M0_RFMT_DUMMY_LEN_LSB |\
0)

pico_default_asm_setup
.section .text

// On RP2350 boot stage2 is always called as a regular function, and should return normally
regular_func _stage2_boot
    push {lr}
_pad_config:
    ldr r3, =PADS_QSPI_BASE
    movs r0, INIT_PAD_SCLK
    str r0, [r3, #PADS_QSPI_GPIO_QSPI_SCLK_OFFSET]
    // SDx: disable input Schmitt to reduce delay
    adds r3, #REG_ALIAS_CLR_BITS
    movs r0, #PADS_QSPI_GPIO_QSPI_SD0_SCHMITT_BITS
    str r0, [r3, #PADS_QSPI_GPIO_QSPI_SD0_OFFSET]
    str r0, [r3, #PADS_QSPI_GPIO_QSPI_SD1_OFFSET]
    str r0, [r3, #PADS_QSPI_GPIO_QSPI_SD2_OFFSET]
    str r0, [r3, #PADS_QSPI_GPIO_QSPI_SD3_OFFSET]

    adds r3, (XIP_QMI_BASE - (PADS_QSPI_BASE + REG_ALIAS_CLR_BITS))

// On QSPI parts we usually need a 01h SR-write command to enable QSPI mode
// (i.e. turn WPn and HOLDn into IO2/IO3)
program_sregs:

    // Need to use direct serial mode to send SR commands. Choose a
    // conservative direct-mode divisor (5 MHz at 150 MHz clk_sys)
    // since the XIP-mode divisor may be unsafe without an RX delay.
    ldr r1, =INIT_DIRECT_CSR
    str r1, [r3, #QMI_DIRECT_CSR_OFFSET]
    // Need to poll for the cooldown on the last XIP transfer to expire
    // (via direct-mode BUSY flag) before it is safe to perform the first
    // direct-mode operation
1:
    ldr r0, [r3, #QMI_DIRECT_CSR_OFFSET]
    tst r0, #QMI_DIRECT_CSR_BUSY_BITS
    bne 1b

    // Check whether SR needs updating
    movs r0, #CMD_READ_STATUS2
    bl read_flash_sreg
    tst r0, #SREG_DATA
    bne _skip_sreg_programming

    // Send write enable command, discard RX
    movs r0, #CMD_WRITE_ENABLE
    str r0, [r3, #QMI_DIRECT_TX_OFFSET]
    bl wait_qmi_ready
    ldr r0, [r3, #QMI_DIRECT_RX_OFFSET]

    // Send status write command followed by data bytes
    movs r0, #CMD_WRITE_STATUS
    str r0, [r3, #QMI_DIRECT_TX_OFFSET]
    movs r0, #0
    str r0, [r3, #QMI_DIRECT_TX_OFFSET]
    movs r0, #SREG_DATA
    str r0, [r3, #QMI_DIRECT_TX_OFFSET]
    bl wait_qmi_ready
    ldr r0, [r3, #QMI_DIRECT_RX_OFFSET]
    ldr r0, [r3, #QMI_DIRECT_RX_OFFSET]
    ldr r0, [r3, #QMI_DIRECT_RX_OFFSET]

    // Poll status register for write completion
1:
    movs r0, #CMD_READ_STATUS
    bl read_flash_sreg
    lsrs r0, #1
    bcs 1b

_skip_sreg_programming:
    // Disable direct mode
    bics r1, #QMI_DIRECT_CSR_EN_BITS
    str r1, [r3, #QMI_DIRECT_CSR_OFFSET]

_qmi_config:
    ldr r0, =INIT_M0_TIMING
    str r0, [r3, #QMI_M0_TIMING_OFFSET]
    ldr r0, =INIT_M0_RCMD
    str r0, [r3, #QMI_M0_RCMD_OFFSET]
    ldr r0, =INIT_M0_RFMT
    str r0, [r3, #QMI_M0_RFMT_OFFSET]

    // Dummy transfer
    mov r1, #XIP_NOCACHE_NOALLOC_BASE
    ldrb r1, [r1]

    // Set prefix length to 0, as flash no longer expects to see commands
    bic r0, #QMI_M0_RFMT_PREFIX_LEN_BITS
    str r0, [r3, #QMI_M0_RFMT_OFFSET]

#include "boot2_helpers/exit_from_boot2.S"
#include "boot2_helpers/wait_qmi_ready.S"
#include "boot2_helpers/read_flash_sreg.S"

.global literals
literals:
.ltorg
