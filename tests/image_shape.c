// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Is a sos.bin of the one shape `update install` takes (src/core/updimg.h)? tools/features.sh asks
// this of every image it builds, so that a linker script or a picotool that writes another shape is
// noticed here, and not on a board that refuses its update.
//
// Usage: image_shape <sos.bin>

#include <stdio.h>

#include "core/slot.h"
#include "core/updimg.h"

int main(int argc, char **argv) {
    static uint8_t head[UPDIMG_HEAD], tail[UPDIMG_TAIL];
    FILE *f = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (!f || fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "usage: image_shape <sos.bin>\n");
        return 2;
    }
    long size = ftell(f);
    updimg_t img;
    if (size < (long)UPDIMG_MIN || fseek(f, 0, SEEK_SET) != 0 ||
        fread(head, sizeof(head), 1, f) != 1 || fseek(f, size - (long)sizeof(tail), SEEK_SET) != 0 ||
        fread(tail, sizeof(tail), 1, f) != 1) {
        fprintf(stderr, "%s: can't be read, or too small\n", argv[1]);
        return 1;
    }
    fclose(f);
    updimg_result_t r = updimg_parse(head, tail, (uint32_t)size, SLOT_SIZE, &img);
    if (r != UPDIMG_OK) {
        fprintf(stderr, "%s: `update install` would refuse this image (updimg_result_t %d)\n",
                argv[1], (int)r);
        return 1;
    }
    return 0;
}
