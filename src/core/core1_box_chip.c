// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/core1_box_chip.h"

#include "hardware/structs/accessctrl.h"
#include "hardware/structs/xip_ctrl.h"
#include "pico/platform.h"

// What keeps Non-secure code from flash and OTP, whatever it runs (datasheet 10.6.2, 10.6.3, 4.4.5): it
// may use neither the flash interface, nor the cache's controls, nor OTP, nor the DMA; no write through
// the flash's window; core 1 is not forced Non-secure; the flash's pins aren't open to it (10.6.1); nor
// is what would act on the next boot or the debug port. Read before every program. With `sh`: shown.
// (OTP's programming registers are for Secure code only in any case: 10.8, "hardwired". The boot ROM's
// calls for Non-secure code, flash and OTP among them, are off until set_ns_api_permission(), which
// nothing here calls: no register shows that.)
bool box_chip_ok(shell_t *sh) {
    const struct {
        const char *name;
        uint32_t value, must_be_0;
    } r[] = {
        {"ACCESSCTRL.XIP_CTRL", accessctrl_hw->xip_ctrl, 3},        // NSP, NSU
        {"ACCESSCTRL.XIP_QMI", accessctrl_hw->xip_qmi, 3},
        {"ACCESSCTRL.XIP_AUX", accessctrl_hw->xip_aux, 3},
        {"ACCESSCTRL.OTP", accessctrl_hw->otp, 3},
        {"ACCESSCTRL.DMA", accessctrl_hw->dma, 3},
        {"ACCESSCTRL.FORCE_CORE_NS", accessctrl_hw->force_core_ns, 2},      // CORE1
        {"ACCESSCTRL.WATCHDOG", accessctrl_hw->watchdog, 3},
        {"ACCESSCTRL.POWMAN", accessctrl_hw->powman, 3},
        {"ACCESSCTRL.SYSCFG", accessctrl_hw->syscfg, 3},
        {"ACCESSCTRL.GPIO_NSMASK1", accessctrl_hw->gpio_nsmask[1],
         ACCESSCTRL_GPIO_NSMASK1_QSPI_SD_BITS | ACCESSCTRL_GPIO_NSMASK1_QSPI_CSN_BITS |
             ACCESSCTRL_GPIO_NSMASK1_QSPI_SCK_BITS},
        {"XIP_CTRL.CTRL", xip_ctrl_hw->ctrl, XIP_CTRL_WRITABLE_M0_BITS | XIP_CTRL_MAINT_NONSEC_BITS},
    };
    bool all = true;
    // And one that must be open: a program's start runs a routine of ours in flash, Secure and unprivileged (docs/design/native.md).
    // Closed it would fault, and say that the program did.
    bool flash = accessctrl_hw->xip_main & ACCESSCTRL_XIP_MAIN_SU_BITS;
    if (!flash)
        all = false;
    if (sh)
        shell_printf(sh, "%s ACCESSCTRL.XIP_MAIN = 0x%03lx, 1 where 0x%03lx\n", flash ? "OK  " : "FAIL",
                     (unsigned long)accessctrl_hw->xip_main, (unsigned long)ACCESSCTRL_XIP_MAIN_SU_BITS);
    for (unsigned i = 0; i < count_of(r); i++) {
        bool ok = !(r[i].value & r[i].must_be_0);
        all = all && ok;
        if (sh)
            shell_printf(sh, "%s %s = 0x%03lx, 0 where 0x%03lx\n", ok ? "OK  " : "FAIL", r[i].name,
                         (unsigned long)r[i].value, (unsigned long)r[i].must_be_0);
    }
    return all;
}
