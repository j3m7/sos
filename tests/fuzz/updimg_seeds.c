// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writes fuzz_updimg.c's seeds into the directory given: images as our build makes them. The build
// runs it, and they aren't in the repository, as nothing that could pass for a firmware image may be
// in a release's source archive (tools/release/no-image-check.py).

#include <stdio.h>
#include <string.h>

#include "core/updimg.h"
#include "updimg_make.h"

// As fuzz_updimg.c takes its input: the image's first HEAD bytes, then its last ones.
#define HEAD 512u
#define SIZE 8192u

static int write_seed(const char *dir, const char *name, int sign, unsigned loads) {
    static _Alignas(4) uint8_t seen[SIZE];
    make_image(UPDIMG_HEAD, sign, loads);
    uint32_t tail = len - def;                  // the last block's length
    make_image(SIZE - tail, sign, loads);
    // A seed that the parser refuses would be of little use: as the fuzzer sees it, zeros between.
    memcpy(seen, img, HEAD);
    memcpy(seen + def, img + def, tail);
    updimg_t out;
    if (len != SIZE || updimg_parse(seen, seen + SIZE - UPDIMG_TAIL, SIZE, SIZE, &out) != UPDIMG_OK) {
        fprintf(stderr, "%s: not an image that updimg.c takes\n", name);
        return 1;
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return 1;
    }
    size_t n = fwrite(img, 1, HEAD, f) + fwrite(img + def, 1, tail, f);
    if (fclose(f) || n != HEAD + tail) {
        perror(path);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: updimg_seeds <directory>\n");
        return 2;
    }
    return write_seed(argv[1], "seed-signed", 1, 2) || write_seed(argv[1], "seed-signed-one-load", 1, 1) ||
           write_seed(argv[1], "seed-unsigned", 0, 2);
}
