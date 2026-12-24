// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/update_cmd.h"

#include <string.h>

#include "core/bootkey.h"
#include "core/slot.h"
#include "core/version.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/flashlayout.h"
#include "core/updback.h"
#include "core/updrun.h"
#endif

// Whether an image is for this board and carrier: its update record is this one's, but for the
// level at the end.
static bool same_kind(const uint8_t *image) {
    static const char mark[] = "SOS-UPDATE=";
    const char *own = slot_update_record() + sizeof(mark) - 1;
    char theirs[64];
    return slot_find_record(image, SLOT_SIZE, mark, theirs, sizeof(theirs)) &&
           !strncmp(own, theirs, (size_t)(strrchr(own, '/') + 1 - own));
}

// What a slot that isn't running holds. Its first sector is erased first and written last, so a
// slot with nothing there holds no image, whatever comes after. (After a power cut in the middle of
// that last write this can name an image that the boot ROM refuses for its hash.)
//
// The slot may lack its first sector while the rest is whole: the boot ROM erases slot A's when it
// confirms an image in B. `update back` has the copy (core/updback.h).
static bool can_go_back(const uint8_t *image) {
#ifdef SOS_UPDATE_INSTALL
    updback_t kept;
    return updback_open(&kept, image, flashlayout_ptr(UPDRUN_FIRST_OFFSET),
                        flashlayout_ptr(UPDRUN_FLAG_OFFSET), SLOT_SIZE, false);
#else
    (void)image;
    return false;
#endif
}

static void show_other(shell_t *sh, slot_id_t slot) {
    const uint8_t *image = slot_bytes(slot);
    const uint8_t *pubkey;
    char version[48];
    shell_printf(sh, "slot %c: ", slot == SLOT_A ? 'A' : 'B');
    if (bootkey_image_pubkey(image, SLOT_SIZE, &pubkey) == BOOTKEY_IMAGE_NO_BLOCKS &&
        !can_go_back(image))
        shell_printf(sh, "empty\n");
    else if (slot_find_record(image, SLOT_SIZE, "SOS-VERSION=", version, sizeof(version)))
        shell_printf(sh, "SOS %s%s\n", version,
                     same_kind(image) ? "" : ", for another board or carrier");
    else
        shell_printf(sh, "an image that doesn't say its version\n");
}

#ifdef SOS_UPDATE_INSTALL
#define USAGE "usage: update [install <file> | keep | back]\n"
#else
#define USAGE "usage: update\n"
#endif

#ifdef SOS_UPDATE_INSTALL
static void show_trial(shell_t *sh) {
    const char *waits_for;
    unsigned left = updrun_time_left_s(&waits_for);
    shell_printf(sh, "on trial, %u:%02u left: %s%s\n", left / 60, left % 60,
                 waits_for ? "waiting for " : "well so far, and kept after its first minute",
                 waits_for ? waits_for : "");
    shell_printf(sh, "settings can't be saved until it is kept ('update keep' does it now)\n");
}

static void show_undone(shell_t *sh, slot_id_t at) {
    updtrial_record_t r;
    if (updrun_record(&r) && r.outcome != UPDTRIAL_KEPT && r.slot != (at == SLOT_B))
        shell_printf(sh, "the last update, to SOS %s, was undone: %s\n", r.version, r.reason);
}

static void keep(shell_t *sh) {
    const char *err = updrun_keep("asked for with 'update keep'");
    if (err) {
        shell_eprintf(sh, "update: not kept: %s\n", err);
        shell_job_failed(sh);
    } else
        shell_printf(sh, "kept: SOS %s starts from now on\n", sos_describe);
}
#endif

void update_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_UPDATE_INSTALL
    if (argc == 3 && !strcmp(argv[1], "install") && argv[2][0]) {
        update_install(sh, argv[2]);
        return;
    }
    if (argc == 2 && !strcmp(argv[1], "keep")) {
        keep(sh);
        return;
    }
    if (argc == 2 && !strcmp(argv[1], "back")) {
        update_back(sh);
        return;
    }
#endif
    (void)argv;
    if (argc > 1) {
        shell_eprintf(sh, USAGE);
        shell_job_failed(sh);
        return;
    }
    slot_id_t at = slot_running();
    if (at != SLOT_A && at != SLOT_B) {
        shell_printf(sh, "running: SOS %s, not from an update slot\n"
                         "flash this board once over USB with tools/flash.sh to give it slots\n",
                     sos_describe);
        return;
    }
    shell_printf(sh, "slot %c: SOS %s, running\n", at == SLOT_A ? 'A' : 'B', sos_describe);
    show_other(sh, at == SLOT_A ? SLOT_B : SLOT_A);
#ifdef SOS_UPDATE_INSTALL
    if (updrun_on_trial())
        show_trial(sh);
    else
        show_undone(sh, at);
#endif
}
