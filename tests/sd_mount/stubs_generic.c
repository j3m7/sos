// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What else src/files/sdcard.c, card_job.c and core1.c link against for test_sd_mount.c. None of it
// is on a mount's path: a call to any of these stops the test and names the function, so that a
// stand-in can't quietly change what the real code does. (The declarations don't match the real
// ones on purpose: nothing may call them.)
#include <stdio.h>
#include <stdlib.h>

static void unexpected(const char *name) {
    fprintf(stderr, "sd_mount: %s() was called, and it has no stand-in\n", name);
    abort();
}

#define STUB(name) void name(void); void name(void) { unexpected(#name); }
STUB(bgcheck_judge_core1)
STUB(bounce_read)
STUB(bounce_write)
STUB(clocks_divided)
STUB(clocks_spi_divider)
STUB(cron_switch_all_off)
STUB(files_cred)
STUB(files_make_dirs)
STUB(fs_background)
STUB(fs_close)
STUB(fs_ext4_group_wait_ms)
STUB(fs_open)
STUB(fs_read)
STUB(fs_remove)
STUB(fs_stat)
STUB(fs_sync_all)
STUB(fs_write)
STUB(gpio_get_function)
STUB(gpio_is_pulled_down)
STUB(gpio_is_pulled_up)
STUB(gpio_set_function)
STUB(gpio_set_pulls)
STUB(owners_adopt)
STUB(owners_user_add)
STUB(owners_write)
STUB(pin_changed_mask)
STUB(progline_clear)
STUB(progline_draw)
STUB(progline_due)
STUB(progline_rate_kbs)
STUB(progline_size)
STUB(progline_time)
STUB(sd_bench_command)
STUB(sd_check_command)
STUB(sd_health_command)
STUB(sd_probe_command)
STUB(sd_scan_command)
STUB(sd_trim_command)
STUB(sdvendor_read)
STUB(stage_make_layout)
STUB(tzshow)
STUB(core1_mem_take)
STUB(core1_tick_off)
STUB(core1_tick_start)
STUB(core1_tick_stop)
STUB(core1_mem_give)

// The linker script's ends of the heap, for core1_owns(), which a mount doesn't call either.
extern char __end__, __HeapLimit;
char __end__, __HeapLimit;
