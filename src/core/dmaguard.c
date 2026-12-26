// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DMA's part of the memory protection: see dmaguard.h.

#include "core/dmaguard.h"

#include <stdint.h>

#include "hardware/dma.h"
#include "hardware/regs/addressmap.h"
#include "hardware/structs/accessctrl.h"
#include "pico/platform.h"

#define KEY 0xacce0000u                 // every write to ACCESSCTRL has it (datasheet 10.6)
#define DMA_CLOSED (ACCESSCTRL_DMA_DMA_BITS | ACCESSCTRL_DMA_SU_BITS)
#define LOCKED (ACCESSCTRL_LOCK_CORE0_BITS | ACCESSCTRL_LOCK_CORE1_BITS)

// Each channel is Secure and unprivileged, which the SPI, PIO, SRAM and XIP accept from reset; the
// SHA-256 block doesn't, and SOS gives it its data without the DMA.
#define CHANNEL DMA_SECCFG_CH0_S_BITS
// The two places ask for Secure and privileged.
#define PLACE (DMA_MPU_LAR0_S_BITS | DMA_MPU_LAR0_P_BITS | DMA_MPU_LAR0_EN_BITS)

extern char __ram_vectors_start[], __ram_vectors_end[];         // config/ld/section_ram_vector_table.incl
extern char __ram_code_start[], __core1_reads_data[];           // config/ld/section_default_data.incl

static const struct { const char *start, *end; } places[] = {   // on 32-byte edges
    {__ram_vectors_start, __ram_vectors_end},
    {__ram_code_start, __core1_reads_data},
};

static uint32_t bar(unsigned i) {
    return (uint32_t)(uintptr_t)places[i].start;
}

static uint32_t lar(unsigned i) {
    return (((uint32_t)(uintptr_t)places[i].end - 1) & DMA_MPU_LAR0_ADDR_BITS) | PLACE;
}

void dmaguard_boot(void) {
    for (unsigned ch = 0; ch < NUM_DMA_CHANNELS; ch++)
        dma_hw->seccfg_ch[ch] = CHANNEL;
    for (unsigned i = 0; i < count_of(places); i++) {
        dma_hw->mpu_region[i].bar = bar(i);
        dma_hw->mpu_region[i].lar = lar(i);
    }
    // The rest of what matters is closed to the DMA from reset: the flash interface, the cache's
    // controls, the watchdog, POWMAN.
    accessctrl_hw->otp = KEY | (accessctrl_hw->otp & ~(ACCESSCTRL_OTP_DMA_BITS | ACCESSCTRL_OTP_CORE1_BITS));
    accessctrl_hw->xip_aux = KEY | (accessctrl_hw->xip_aux & ~ACCESSCTRL_XIP_AUX_DMA_BITS);
    // Nor do the DMA's registers take unprivileged code, which its channels' own level now would.
    accessctrl_hw->dma = KEY | (accessctrl_hw->dma & ~DMA_CLOSED);
    // In one write: after it this core can't lock anything more. The debugger isn't locked out. A
    // watchdog reset, which every restart of SOS is, clears it before the boot ROM runs. A debugger's
    // reset of the core alone doesn't.
    accessctrl_hw->lock = KEY | LOCKED;
}

bool dmaguard_holds(void) {
    const uint32_t level = DMA_SECCFG_CH0_S_BITS | DMA_SECCFG_CH0_P_BITS;
    for (unsigned ch = 0; ch < NUM_DMA_CHANNELS; ch++)
        if ((dma_hw->seccfg_ch[ch] & level) != CHANNEL)
            return false;
    for (unsigned i = 0; i < count_of(places); i++)
        if (dma_hw->mpu_region[i].bar != bar(i) || dma_hw->mpu_region[i].lar != lar(i))
            return false;
    return !(accessctrl_hw->otp & (ACCESSCTRL_OTP_DMA_BITS | ACCESSCTRL_OTP_CORE1_BITS)) &&
           !(accessctrl_hw->xip_aux & ACCESSCTRL_XIP_AUX_DMA_BITS) &&
           !(accessctrl_hw->dma & DMA_CLOSED) &&
           (accessctrl_hw->lock & LOCKED) == LOCKED;
}

#ifdef SOS_TEST_COMMANDS
// One word from `from` to `to`: 0, or the channel's error bits.
static uint32_t copy(int ch, volatile void *to, const volatile void *from) {
    const uint32_t errors = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    dma_channel_config c = dma_channel_get_default_config((uint)ch);
    dma_channel_configure((uint)ch, &c, to, from, 1, true);
    while (dma_channel_is_busy((uint)ch) && !(dma_hw->ch[ch].ctrl_trig & errors))
        tight_loop_contents();
    uint32_t got = dma_hw->ch[ch].ctrl_trig & errors;
    dma_channel_abort((uint)ch);
    hw_set_bits(&dma_hw->ch[ch].al1_ctrl, errors);      // write 1 to clear
    return got;
}

const char *dmaguard_test(void) {
    static volatile uint32_t word, other;
    int ch = dma_claim_unused_channel(false);
    if (ch < 0)
        return "no free channel";
    const char *bad = NULL;
    volatile uint32_t *code = (volatile uint32_t *)(uintptr_t)__ram_code_start;
    volatile uint32_t *vectors = (volatile uint32_t *)(uintptr_t)__ram_vectors_start;
    // What would be written is what is there, so that nothing breaks if it isn't stopped.
    word = *code;
    if (!(copy(ch, code, &word) & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS))
        bad = "a write to the code in RAM";
    word = *vectors;
    if (!(copy(ch, vectors, &word) & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS))
        bad = "a write to the interrupt table";
    if (!(copy(ch, &other, code) & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS))
        bad = "a read of the code in RAM";
    if (!(copy(ch, &other, vectors) & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS))
        bad = "a read of the interrupt table";
    if (!(copy(ch, &other, (const void *)OTP_DATA_BASE) & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS))
        bad = "a read of OTP";
    if (!(copy(ch, &other, &dma_hw->intr) & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS))
        bad = "a read of the DMA's registers";
    word = 0x5a5a1234;
    other = 0;
    if (copy(ch, &other, &word) || other != word)
        bad = "a copy in ordinary memory, which didn't work";
    dma_channel_unclaim((uint)ch);
    return bad;
}
#endif
