// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log files' platform side (core/logfile.h): the SD card through the file layer, the clock,
// and the boot marker's text. Everything runs on core 0, in the main loop, like every other user
// of the card (the shell, SFTP, programs' calls), so the card is never used from two places at once.

#include "core/logfile.h"
#include "core/logfile_fat.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "pico/stdlib.h"

#include "core/config.h"
#include "core/resetwhy.h"
#include "core/settings.h"
#include "core/version.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "time/timesync.h"

static uint64_t now_us(void) { return time_us_64(); }

static bool wall_us(int64_t *us) {
    if (!timesync_clock_set())
        return false;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    return true;
}

static void boot_text(char *buf, size_t len) {
    char name[VERSION_NAME_MAX];
    version_name(name, sizeof name, sos_describe, sos_version);
    snprintf(buf, len, "SOS %s, last reset: %s", name, resetwhy_text());
}

static void retry_mount(void) { sdcard_mount_retry(); }

static const logfile_hooks_t hooks = {
    now_us, wall_us, sdcard_mounted, files_card_last, logfile_fat_append, boot_text,
    retry_mount, logfile_fat_rotate_file, logfile_fat_load_rotated, logfile_fat_save_rotated,
    sdcard_last_mount_us, logfile_fat_temporary,
};

void logfile_apply_settings(void) {
    const sos_config_t *cfg = settings();
    logfile_set_rotation(cfg->log_rotate_days ? cfg->log_rotate_days
                                              : CONFIG_LOG_ROTATE_DAYS_DEFAULT,
                         cfg->log_rotate_minute);
}

// Start writing, and mount the card for it once now: the configuration is loaded, so an
// encrypted card opens. Without a card that's one "mount failed" line; the writer then retries
// quietly every minute (sdcard_mount_retry), and any other mount starts the files too.
void logfile_start(void) {
    logfile_init(&hooks);
    logfile_apply_settings();
    sdcard_mount(NULL);
}
