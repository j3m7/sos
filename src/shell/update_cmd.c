// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/update_cmd.h"

#include <string.h>

#include "core/bootkey.h"
#include "core/slot.h"
#include "core/version.h"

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
static void show_other(shell_t *sh, slot_id_t slot) {
    const uint8_t *image = slot_bytes(slot);
    const uint8_t *pubkey;
    char version[48];
    shell_printf(sh, "slot %c: ", slot == SLOT_A ? 'A' : 'B');
    if (bootkey_image_pubkey(image, SLOT_SIZE, &pubkey) == BOOTKEY_IMAGE_NO_BLOCKS)
        shell_printf(sh, "empty\n");
    else if (slot_find_record(image, SLOT_SIZE, "SOS-VERSION=", version, sizeof(version)))
        shell_printf(sh, "SOS %s%s\n", version,
                     same_kind(image) ? "" : ", for another board or carrier");
    else
        shell_printf(sh, "an image that doesn't say its version\n");
}

#ifdef SOS_UPDATE_INSTALL
#define USAGE "usage: update [install <file>]\n"
#else
#define USAGE "usage: update\n"
#endif

void update_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_UPDATE_INSTALL
    if (argc == 3 && !strcmp(argv[1], "install") && argv[2][0]) {
        update_install(sh, argv[2]);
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
}
